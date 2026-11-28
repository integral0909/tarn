#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "index/types.h"
#include "util/bytes.h"
#include "util/file.h"

namespace tarn {

// Term dictionary (.tim).
//
// Terms are grouped per field, sorted by bytes, in blocks of up to 32
// front-coded entries. After the blocks comes a block index with the first
// term of every block, which readers keep in memory and binary search.
class TermDictWriter {
public:
    static constexpr std::size_t kBlockTerms = 32;

    explicit TermDictWriter(fs::FileWriter& out) : out_(out) {}

    void begin_field(std::uint32_t field);
    // Terms must arrive in strictly increasing byte order within a field.
    void add(std::string_view term, const TermMeta& meta);
    void end_field(std::uint32_t doc_count, std::uint64_t sum_ttf);
    // Writes the block index. The caller then finishes the file.
    void finish();

private:
    struct BlockRef {
        std::string first;
        std::uint64_t offset;
        std::uint32_t count;
        std::uint64_t pst_base;
        std::uint64_t pos_base;
    };
    struct FieldIndex {
        FieldStats stats;
        std::vector<BlockRef> blocks;
    };
    void flush_block();

    fs::FileWriter& out_;
    std::vector<FieldIndex> fields_;
    std::vector<std::pair<std::string, TermMeta>> pending_;
    std::string last_;
    bool in_field_ = false;
};

class TermDictReader;

// Cursor over the terms of one field in sorted order.
class TermsEnum {
public:
    TermsEnum(const TermDictReader& r, std::size_t field_index);

    // Positions at the first term >= target. Returns false at the end.
    bool seek_ceil(std::string_view target);
    // Positions at the first term. Returns false if the field is empty.
    bool first();
    bool next();
    bool valid() const { return valid_; }
    const std::string& term() const { return terms_[pos_]; }
    const TermMeta& meta() const { return metas_[pos_]; }

private:
    void load(std::size_t block);
    const TermDictReader& r_;
    std::size_t field_;
    std::size_t block_ = static_cast<std::size_t>(-1);
    std::vector<std::string> terms_;
    std::vector<TermMeta> metas_;
    std::size_t pos_ = 0;
    bool valid_ = false;
};

class TermDictReader {
public:
    // body is the .tim file without header and footer; it must outlive
    // the reader.
    explicit TermDictReader(std::string_view body);

    std::optional<TermMeta> lookup(std::uint32_t field, std::string_view term) const;
    const FieldStats* stats(std::uint32_t field) const;
    std::vector<FieldStats> all_stats() const;
    // nullptr if the field has no terms in this segment.
    std::unique_ptr<TermsEnum> terms(std::uint32_t field) const;
    // Fully decodes every block and checks ordering; throws CorruptionError.
    void verify() const;

private:
    friend class TermsEnum;
    struct BlockRef {
        std::string first;
        std::uint64_t offset;
        std::uint32_t count;
        std::uint64_t pst_base;
        std::uint64_t pos_base;
    };
    struct FieldIndex {
        FieldStats stats;
        std::vector<BlockRef> blocks;
    };
    const FieldIndex* find_field(std::uint32_t field) const;
    void decode_block(const FieldIndex& f, std::size_t b, std::vector<std::string>& terms,
                      std::vector<TermMeta>& metas) const;

    std::string_view body_;
    std::vector<FieldIndex> fields_;
};

}  // namespace tarn
