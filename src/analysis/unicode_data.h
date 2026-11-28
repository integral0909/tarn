#pragma once

#include <cstddef>
#include <cstdint>

namespace tarn::unicode_data {

struct ClassRange {
    std::uint32_t lo;
    std::uint32_t hi;
    std::uint8_t klass;
};

struct FoldPair {
    std::uint32_t from;
    std::uint32_t to;
};

struct AccentFold {
    std::uint32_t from;
    std::uint32_t to[2];  // second entry is 0 when the replacement is one char
};

extern const ClassRange kClassRanges[];
extern const std::size_t kClassRangeCount;
extern const FoldPair kCaseFolds[];
extern const std::size_t kCaseFoldCount;
extern const AccentFold kAccentFolds[];
extern const std::size_t kAccentFoldCount;

}  // namespace tarn::unicode_data
