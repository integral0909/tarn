#include "analysis/analyzer.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <unordered_map>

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

// Stemming is the most expensive filter, and word frequencies are skewed,
// so each thread keeps a bounded cache of recent results.
const std::string& stem_cached(const std::string& word) {
    thread_local std::unordered_map<std::string, std::string> cache;
    auto it = cache.find(word);
    if (it != cache.end()) return it->second;
    if (cache.size() > 200000) cache.clear();
    return cache.emplace(word, porter2_stem(word)).first->second;
}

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
    bool ascii = true;
    for (char c : s)
        if (static_cast<unsigned char>(c) >= 0x80) {
            ascii = false;
            break;
        }
    if (ascii) {
        // Fast path: ASCII has no accents and simple case folding.
        if (cfg_.lowercase)
            for (char& c : s)
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    }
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
        if (cfg_.stem) t.text = stem_cached(t.text);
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
