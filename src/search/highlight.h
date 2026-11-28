#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/analyzer.h"

namespace tarn {

// Terms of one field that should be marked in snippets.
struct HighlightTerms {
    std::set<std::string> exact;
    std::vector<std::string> prefixes;
    bool empty() const { return exact.empty() && prefixes.empty(); }
    bool matches(std::string_view term) const;
};

struct Highlight {
    std::string snippet;  // fragment with matches wrapped in <em></em>
    // Byte offsets [start, end) of every match in the field value.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> offsets;
};

// Re-analyzes text and marks tokens that match terms. The snippet is the
// window of about fragment_size bytes with the most distinct matches.
Highlight highlight(std::string_view text, const Analyzer& analyzer, const HighlightTerms& terms,
                    std::size_t fragment_size);

}  // namespace tarn
