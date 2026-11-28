#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "index/docvalues.h"
#include "index/norms.h"
#include "index/postings.h"
#include "index/schema.h"
#include "index/stored.h"
#include "index/termdict.h"
#include "util/bitmap.h"
#include "util/file.h"

namespace tarn {

// Extensions of the files that make up one segment.
extern const char* const kSegmentExtensions[6];  // tim pst pos nrm sto dvs

std::string segment_file(const std::string& name, const char* ext);
std::string deletes_file(const std::string& name, std::uint64_t gen);

struct SegmentInfo {
    std::string name;
    std::uint32_t doc_count = 0;
    std::uint64_t del_gen = 0;  // 0 means no deletes file
    std::uint32_t del_count = 0;
    std::uint64_t size_bytes = 0;
};

// Writes the files of one segment. Fields must be written in increasing
// field id order; set_norms for a field must come before its terms.
class SegmentWriter {
public:
    SegmentWriter(std::string dir, std::string name, std::uint32_t doc_count);
    ~SegmentWriter();

    void set_norms(std::uint32_t field, std::vector<std::uint32_t> lengths);
    void begin_field(std::uint32_t field, bool has_positions);
    void add_term(std::string_view term, const DocId* docs, const std::uint32_t* freqs, std::size_t n,
                  const std::uint32_t* positions);
    void end_field(std::uint32_t doc_count, std::uint64_t sum_ttf);
    void add_stored(std::string_view source);
    void set_doc_values(std::vector<DocValuesColumn> cols);
    // Closes all files. Returns the info with size_bytes filled in.
    SegmentInfo finish(bool sync);
    // Removes partially written files (after a failure).
    void abort();

private:
    std::string dir_;
    std::string name_;
    std::uint32_t doc_count_;
    std::unique_ptr<fs::FileWriter> tim_, pst_, pos_, sto_;
    std::unique_ptr<TermDictWriter> dict_;
    std::unique_ptr<PostingsWriter> postings_;
    std::unique_ptr<StoredWriter> stored_;
    std::map<std::uint32_t, std::vector<std::uint32_t>> norms_;
    std::vector<std::uint64_t> norm_scratch_;
    ByteWriter norm_bytes_;
    NormsView current_norms_;
    bool has_positions_ = false;
    std::vector<DocValuesColumn> dv_;
    bool finished_ = false;
};

// Read access to the immutable files of one segment. Shared by all
// snapshots that contain the segment. When the last reference goes away
// and the segment was marked obsolete, its files are deleted.
class SegmentCore {
public:
    SegmentCore(std::string dir, std::string name, std::uint32_t doc_count, bool verify_crc);
    ~SegmentCore();
    SegmentCore(const SegmentCore&) = delete;
    SegmentCore& operator=(const SegmentCore&) = delete;

    const std::string& name() const { return name_; }
    std::uint32_t doc_count() const { return doc_count_; }

    std::optional<TermMeta> term(std::uint32_t field, std::string_view text) const {
        return dict_->lookup(field, text);
    }
    std::unique_ptr<PostingsIterator> postings(std::uint32_t field, const TermMeta& meta, bool positions) const;
    std::unique_ptr<PostingsIterator> postings(std::uint32_t field, std::string_view text, bool positions) const;
    std::unique_ptr<TermsEnum> terms(std::uint32_t field) const { return dict_->terms(field); }
    const FieldStats* field_stats(std::uint32_t field) const { return dict_->stats(field); }
    std::vector<FieldStats> all_field_stats() const { return dict_->all_stats(); }
    bool has_positions(std::uint32_t field) const;
    NormsView norms(std::uint32_t field) const;
    std::string stored(DocId doc) const { return stored_->get(doc); }
    const KeywordValues* keyword_values(std::uint32_t field) const { return dv_->keyword(field); }
    const NumericValues* numeric_values(std::uint32_t field) const { return dv_->numeric(field); }
    std::uint64_t size_bytes() const { return size_bytes_; }

    // Checksums every file and decodes every structure.
    void verify() const;

    // Delete the files when the last reference is dropped.
    void mark_obsolete() { obsolete_ = true; }
    bool obsolete() const { return obsolete_; }

private:
    std::string dir_;
    std::string name_;
    std::uint32_t doc_count_;
    std::unique_ptr<fs::IndexFile> tim_, pst_, pos_, nrm_, sto_, dvs_;
    std::unique_ptr<TermDictReader> dict_;
    std::unique_ptr<StoredReader> stored_;
    std::unique_ptr<DocValuesReader> dv_;
    struct NormInfo {
        NormsView view;
        bool positions;
    };
    std::map<std::uint32_t, NormInfo> norms_;
    std::uint64_t size_bytes_ = 0;
    std::atomic<bool> obsolete_{false};
};

// Writes a deletes bitmap file for a segment generation.
void write_deletes(const std::string& dir, const std::string& name, std::uint64_t gen, const Bitmap& bits, bool sync);
Bitmap read_deletes(const std::string& dir, const std::string& name, std::uint64_t gen, std::uint32_t doc_count);

// In-memory buffer of recently added documents, flushed as a segment.
class MemSegment {
public:
    explicit MemSegment(const Schema& schema) : schema_(&schema) {}

    // Adds an analyzed document; returns its buffer-local doc id.
    DocId add(const AnalyzedDoc& doc);
    // Marks the buffered doc with this id (if any) deleted.
    bool remove(std::string_view id);
    std::uint32_t doc_count() const { return static_cast<std::uint32_t>(sources_.size()); }
    std::uint32_t live_count() const { return doc_count() - deleted_.count_set(); }
    std::size_t ram_bytes() const { return ram_; }
    bool empty() const { return sources_.empty(); }

    // Writes the buffer as a segment. Returns the info and the deletes
    // that apply to it (documents replaced while still buffered).
    SegmentInfo flush(const std::string& dir, const std::string& name, bool sync, Bitmap& deletes) const;

private:
    struct TermBuf {
        std::vector<DocId> docs;
        std::vector<std::uint32_t> freqs;
        std::vector<std::uint32_t> positions;
    };
    struct FieldBuf {
        std::unordered_map<std::string, TermBuf> terms;
        std::vector<std::uint32_t> lengths;
        std::uint32_t doc_count = 0;
        std::uint64_t sum_ttf = 0;
    };
    struct DeletedSet {
        std::vector<bool> bits;
        std::uint32_t n = 0;
        std::uint32_t count_set() const { return n; }
    };
    const Schema* schema_;
    std::map<std::uint32_t, FieldBuf> fields_;
    std::map<std::uint32_t, DocValuesColumn> dv_;
    std::vector<std::string> sources_;
    std::unordered_map<std::string, DocId> ids_;
    DeletedSet deleted_;
    std::size_t ram_ = 0;
};

}  // namespace tarn
