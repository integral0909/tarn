#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "index/norms.h"
#include "index/types.h"
#include "util/bytes.h"
#include "util/file.h"

namespace tarn {

// Postings layout for one term (see docs/internals.md):
//
//   df < 128 : one varint-coded "tail" block
//   df >= 128: skip table (one entry per block), then the blocks. Full
//              blocks hold 128 docs as bit-packed deltas and frequencies;
//              the last block may be a varint tail.
//
// Skip entries carry the last doc id of the block, byte lengths and the
// block's impact (largest term frequency, smallest field length), which is
// what block-max WAND needs to bound scores without decoding the block.
class PostingsWriter {
public:
    PostingsWriter(fs::FileWriter& pst, fs::FileWriter* pos) : pst_(pst), pos_(pos) {}

    // docs must be strictly increasing; freqs >= 1. positions holds
    // sum(freqs) entries (ascending per doc) when the field has positions.
    TermMeta add(const DocId* docs, const std::uint32_t* freqs, std::size_t n, const std::uint32_t* positions,
                 const NormsView& norms);

private:
    fs::FileWriter& pst_;
    fs::FileWriter* pos_;
    ByteWriter scratch_;
    ByteWriter blocks_;
    ByteWriter posbuf_;
};

struct SkipEntry {
    DocId last_doc = 0;
    std::uint64_t data_off = 0;  // relative to the first block
    std::uint64_t pos_off = 0;   // relative to TermMeta::pos_offset
    std::uint32_t max_tf = 0;
    std::uint32_t min_len = 0;
};

class PostingsIterator {
public:
    PostingsIterator(const unsigned char* pst, std::size_t pst_size, const unsigned char* pos, std::size_t pos_size,
                     const TermMeta& meta, bool has_positions, const NormsView& norms);

    DocId doc() const { return doc_; }
    DocId next();
    DocId advance(DocId target);
    std::uint32_t freq() const { return freqs_[idx_]; }
    std::uint32_t df() const { return meta_.df; }
    const std::vector<std::uint32_t>& positions();

    // Block-max support. shallow_advance moves the impact cursor to the
    // block that may contain target without decoding it.
    void shallow_advance(DocId target);
    DocId block_last_doc() const;  // kNoMoreDocs if past the end
    std::uint32_t block_max_tf() const;
    std::uint32_t block_min_len() const;
    std::uint32_t term_max_tf() const { return term_max_tf_; }
    std::uint32_t term_min_len() const { return term_min_len_; }
    std::size_t num_blocks() const { return skips_.size(); }

private:
    void load_block(std::size_t b);

    const unsigned char* pst_;
    std::size_t pst_size_;
    const unsigned char* pos_;
    std::size_t pos_size_;
    TermMeta meta_;
    bool has_positions_;
    std::vector<SkipEntry> skips_;
    std::uint64_t blocks_start_ = 0;  // absolute offset in .pst of block 0
    std::size_t full_blocks_ = 0;
    bool started_ = false;
    std::size_t block_ = 0;
    std::size_t peek_ = 0;
    std::uint32_t docs_[128];
    std::uint32_t freqs_[128];
    std::size_t count_ = 0;
    std::size_t idx_ = 0;
    DocId doc_ = 0;
    std::uint32_t term_max_tf_ = 0;
    std::uint32_t term_min_len_ = 0;
    // Positions state for the current block.
    ByteReader pos_reader_;
    std::size_t pos_doc_ = 0;  // index of the doc whose positions start at pos_reader_
    std::size_t pos_cached_ = static_cast<std::size_t>(-1);
    std::vector<std::uint32_t> positions_;
};

}  // namespace tarn
