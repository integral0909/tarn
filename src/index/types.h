#pragma once

#include <cstdint>
#include <limits>

namespace tarn {

using DocId = std::uint32_t;
constexpr DocId kNoMoreDocs = std::numeric_limits<DocId>::max();

// Where a term's postings live and how many there are.
struct TermMeta {
    std::uint32_t df = 0;          // number of documents containing the term
    std::uint64_t ttf = 0;         // total occurrences over all documents
    std::uint64_t pst_offset = 0;  // start of the term in the .pst file
    std::uint64_t pos_offset = 0;  // start of the term in the .pos file
};

// Per-field statistics stored with the term dictionary.
struct FieldStats {
    std::uint32_t field = 0;
    std::uint32_t doc_count = 0;   // documents with at least one term
    std::uint64_t sum_ttf = 0;     // total number of tokens in the field
    std::uint64_t term_count = 0;  // distinct terms
};

}  // namespace tarn
