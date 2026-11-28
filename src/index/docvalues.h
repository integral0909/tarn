#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "index/types.h"
#include "util/bitmap.h"
#include "util/file.h"

namespace tarn {

enum class DocValuesType : std::uint8_t { Keyword = 1, Numeric = 2 };

// Column of per-document values for one field, used for sorting, facets
// and range filters.
struct DocValuesColumn {
    std::uint32_t field = 0;
    DocValuesType type = DocValuesType::Keyword;
    std::vector<std::optional<std::string>> keywords;  // when Keyword
    std::vector<std::optional<double>> numbers;        // when Numeric
};

// Doc values file (.dvs). Per field:
//   keyword: sorted unique values with an offset table, then per-doc
//            (ordinal + 1) bit-packed; 0 means "no value".
//   numeric: presence bitmap, then 8-byte IEEE doubles per doc.
void write_doc_values(fs::FileWriter& out, std::uint32_t doc_count, const std::vector<DocValuesColumn>& columns);

class KeywordValues {
public:
    // Ordinal of doc's value, or -1 when it has none.
    std::int64_t ord(DocId doc) const {
        if (doc >= docs_) return -1;
        return static_cast<std::int64_t>(packed::get(ords_, bits_, doc)) - 1;
    }
    std::string_view value(std::uint32_t ord) const;
    std::uint32_t value_count() const { return nvalues_; }
    // Ordinal of an exact value, or -1.
    std::int64_t find(std::string_view v) const;
    // First ordinal with value >= v.
    std::uint32_t lower_bound(std::string_view v) const;

private:
    friend class DocValuesReader;
    const unsigned char* offsets_ = nullptr;  // (nvalues + 1) u32
    const unsigned char* strings_ = nullptr;
    const unsigned char* ords_ = nullptr;
    int bits_ = 0;
    std::uint32_t nvalues_ = 0;
    std::uint32_t docs_ = 0;
    std::size_t strings_len_ = 0;
};

class NumericValues {
public:
    bool has(DocId doc) const { return doc < docs_ && ((present_[doc >> 3] >> (doc & 7)) & 1); }
    double get(DocId doc) const;

private:
    friend class DocValuesReader;
    const unsigned char* present_ = nullptr;
    const unsigned char* values_ = nullptr;
    std::uint32_t docs_ = 0;
};

class DocValuesReader {
public:
    DocValuesReader(const unsigned char* file_data, std::size_t body_end);
    const KeywordValues* keyword(std::uint32_t field) const;
    const NumericValues* numeric(std::uint32_t field) const;
    std::uint32_t doc_count() const { return docs_; }
    void verify() const;

private:
    std::uint32_t docs_ = 0;
    std::map<std::uint32_t, KeywordValues> kw_;
    std::map<std::uint32_t, NumericValues> num_;
};

}  // namespace tarn
