#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/tokenizer.h"

namespace tarn {

// Options for one analysis chain. The chain is always:
//   tokenize -> case fold -> accent fold -> stop words -> stem
// with each filter switched on or off.
struct AnalyzerConfig {
    std::string name = "standard";
    bool keyword = false;  // the whole value is one token
    bool lowercase = true;
    bool fold_accents = true;
    bool stop_words = false;  // English stop word list
    bool stem = false;        // Porter2 English stemmer
};

class Analyzer {
public:
    explicit Analyzer(AnalyzerConfig cfg) : cfg_(std::move(cfg)) {}

    // Named configurations: "standard", "english", "simple", "keyword".
    // Throws Error for an unknown name.
    static AnalyzerConfig named(std::string_view name);

    const AnalyzerConfig& config() const { return cfg_; }

    // Appends normalized tokens. Positions start at first_position; removed
    // stop words leave a gap in positions. Offsets are byte offsets into
    // text plus base_offset.
    void analyze(std::string_view text, std::vector<Token>& out, std::uint32_t first_position = 0,
                 std::uint32_t base_offset = 0) const;

    // Normalizes one already-split term (used for prefix and fuzzy query
    // terms, which must not be stemmed).
    std::string normalize(std::string_view term) const;

    // Convenience: normalized term texts only.
    std::vector<std::string> terms(std::string_view text) const;

private:
    AnalyzerConfig cfg_;
};

bool is_english_stop_word(std::string_view w);

}  // namespace tarn
