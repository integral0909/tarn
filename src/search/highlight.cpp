#include "search/highlight.h"

#include <algorithm>

namespace tarn {

bool HighlightTerms::matches(std::string_view term) const {
    if (exact.count(std::string(term))) return true;
    for (const auto& p : prefixes)
        if (term.substr(0, p.size()) == p) return true;
    return false;
}

namespace {

// Moves pos back to the start of a UTF-8 sequence.
std::size_t char_start(std::string_view s, std::size_t pos) {
    while (pos > 0 && pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) --pos;
    return pos;
}

}  // namespace

Highlight highlight(std::string_view text, const Analyzer& analyzer, const HighlightTerms& terms,
                    std::size_t fragment_size) {
    Highlight h;
    std::vector<Token> toks;
    analyzer.analyze(text, toks);
    std::vector<const Token*> hits;
    for (const auto& t : toks)
        if (terms.matches(t.text)) {
            hits.push_back(&t);
            h.offsets.emplace_back(t.start, t.end);
        }
    if (fragment_size == 0) fragment_size = 160;

    std::size_t start = 0;
    std::size_t end = std::min(text.size(), fragment_size);
    if (!hits.empty()) {
        // Pick the match that starts the window with the most distinct terms.
        std::size_t best = 0;
        std::size_t best_count = 0;
        for (std::size_t i = 0; i < hits.size(); ++i) {
            std::set<std::string_view> distinct;
            for (std::size_t j = i; j < hits.size() && hits[j]->end - hits[i]->start <= fragment_size; ++j)
                distinct.insert(hits[j]->text);
            if (distinct.size() > best_count) {
                best_count = distinct.size();
                best = i;
            }
        }
        std::size_t first = hits[best]->start;
        std::size_t lead = fragment_size / 4;
        start = first > lead ? first - lead : 0;
        // Start at a token boundary.
        for (const auto& t : toks) {
            if (start == 0) break;
            if (t.start >= start) {
                start = std::min<std::size_t>(t.start, first);
                break;
            }
        }
        end = std::min(text.size(), start + fragment_size);
    }
    // End at a token boundary when cutting inside a token.
    for (const auto& t : toks) {
        if (t.start < end && t.end > end) {
            end = t.start > start ? t.start : t.end;
            break;
        }
    }
    start = char_start(text, start);
    end = char_start(text, end);

    std::string out;
    if (start > 0) out += "\xE2\x80\xA6";  // ellipsis
    std::size_t p = start;
    for (const Token* t : hits) {
        if (t->start < start || t->end > end) continue;
        out.append(text.substr(p, t->start - p));
        out += "<em>";
        out.append(text.substr(t->start, t->end - t->start));
        out += "</em>";
        p = t->end;
    }
    out.append(text.substr(p, end - p));
    if (end < text.size()) out += "\xE2\x80\xA6";
    h.snippet = std::move(out);
    return h;
}

}  // namespace tarn
