#include "analysis/analyzer.h"

#include <algorithm>
#include <iterator>

#include "analysis/porter2.h"
#include "analysis/unicode.h"
#include "util/error.h"
#include "util/utf8.h"

namespace tarn {

namespace {

// The Snowball English stop word list (without contractions).
constexpr std::string_view kStopWords[] = {
    "a",       "about",  "above",  "after",      "again",      "against", "all",     "am",        "an",      "and",
    "any",     "are",    "as",     "at",         "be",         "because", "been",    "before",    "being",   "below",
    "between", "both",   "but",    "by",         "can",        "cannot",  "could",   "did",       "do",      "does",
    "doing",   "down",   "during", "each",       "few",        "for",     "from",    "further",   "had",     "has",
    "have",    "having", "he",     "her",        "here",       "hers",    "herself", "him",       "himself", "his",
    "how",     "i",      "if",     "in",         "into",       "is",      "it",      "its",       "itself",  "me",
    "more",    "most",   "my",     "myself",     "no",         "nor",     "not",     "of",        "off",     "on",
    "once",    "only",   "or",     "other",      "ought",      "our",     "ours",    "ourselves", "out",     "over",
    "own",     "same",   "she",    "should",     "so",         "some",    "such",    "than",      "that",    "the",
    "their",   "theirs", "them",   "themselves", "then",       "there",   "these",   "they",      "this",    "those",
    "through", "to",     "too",    "under",      "until",      "up",      "very",    "was",       "we",      "were",
    "what",    "when",   "where",  "which",      "while",      "who",     "whom",    "why",       "with",    "would",
    "you",     "your",   "yours",  "yourself",   "yourselves", "will",    "just",
};

}  // namespace

bool is_english_stop_word(std::string_view w) {
    static const std::vector<std::string_view> sorted = [] {
        std::vector<std::string_view> v(std::begin(kStopWords), std::end(kStopWords));
        std::sort(v.begin(), v.end());
        return v;
    }();
    return std::binary_search(sorted.begin(), sorted.end(), w);
}

AnalyzerConfig Analyzer::named(std::string_view name) {
    AnalyzerConfig c;
    c.name = std::string(name);
    if (name == "standard") return c;
    if (name == "english") {
        c.stop_words = true;
        c.stem = true;
        return c;
    }
    if (name == "simple") {
        c.fold_accents = false;
        return c;
    }
    if (name == "keyword") {
        c.keyword = true;
        c.lowercase = false;
        c.fold_accents = false;
        return c;
    }
    throw Error("unknown analyzer: " + std::string(name));
}

std::string Analyzer::normalize(std::string_view term) const {
    std::string s(term);
    if (cfg_.lowercase) s = unicode::fold_case(s);
    if (cfg_.fold_accents) s = unicode::fold_accents(s);
    return s;
}

void Analyzer::analyze(std::string_view text, std::vector<Token>& out, std::uint32_t first_position,
                       std::uint32_t base_offset) const {
    if (cfg_.keyword) {
        out.push_back(
            Token{normalize(text), first_position, base_offset, static_cast<std::uint32_t>(base_offset + text.size())});
        return;
    }
    std::size_t begin = out.size();
    Tokenizer::tokenize(text, out, first_position, base_offset);
    std::size_t w = begin;
    for (std::size_t i = begin; i < out.size(); ++i) {
        Token& t = out[i];
        t.text = normalize(t.text);
        if (cfg_.stop_words && is_english_stop_word(t.text)) continue;
        if (cfg_.stem) t.text = porter2_stem(t.text);
        if (w != i) out[w] = std::move(t);
        ++w;
    }
    out.resize(w);
}

std::vector<std::string> Analyzer::terms(std::string_view text) const {
    std::vector<Token> toks;
    analyze(text, toks);
    std::vector<std::string> out;
    out.reserve(toks.size());
    for (auto& t : toks) out.push_back(std::move(t.text));
    return out;
}

}  // namespace tarn
