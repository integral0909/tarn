#include "search/levenshtein.h"

#include <algorithm>

#include "util/utf8.h"

namespace tarn {

namespace {
std::u32string decode_all(std::string_view s) {
    std::u32string out;
    std::size_t p = 0;
    while (p < s.size()) out.push_back(utf8::decode(s, p));
    return out;
}
}  // namespace

LevenshteinAutomaton::LevenshteinAutomaton(std::string_view word, int max_edits)
    : word_(decode_all(word)), max_edits_(max_edits) {
    intern(close({{0u, 0u}}));
}

LevenshteinAutomaton::StateSet LevenshteinAutomaton::close(StateSet s) const {
    // Epsilon closure: deleting a query character costs one edit.
    std::vector<NfaState> stack(s.begin(), s.end());
    while (!stack.empty()) {
        auto [i, e] = stack.back();
        stack.pop_back();
        if (i < word_.size() && e < static_cast<std::uint32_t>(max_edits_)) {
            NfaState n{i + 1, e + 1};
            if (std::find(s.begin(), s.end(), n) == s.end()) {
                s.push_back(n);
                stack.push_back(n);
            }
        }
    }
    // Drop states subsumed by a state with the same offset and fewer
    // edits; (i, e) also subsumes (i + k, e + k) is not used to keep this
    // simple but exact.
    std::sort(s.begin(), s.end());
    StateSet out;
    for (const auto& st : s) {
        bool subsumed = false;
        for (const auto& o : out)
            if (o.first == st.first && o.second <= st.second) subsumed = true;
        if (!subsumed) out.push_back(st);
    }
    return out;
}

int LevenshteinAutomaton::intern(StateSet s) {
    auto it = ids_.find(s);
    if (it != ids_.end()) return it->second;
    int id = static_cast<int>(states_.size());
    ids_.emplace(s, id);
    states_.push_back(std::move(s));
    transitions_.emplace_back();
    return id;
}

int LevenshteinAutomaton::step(int state, char32_t c) {
    if (state == kDead) return kDead;
    // Characters that do not occur in the word all behave the same.
    bool in_word = word_.find(c) != std::u32string::npos;
    char32_t key = in_word ? c : kOther;
    auto& tr = transitions_[static_cast<std::size_t>(state)];
    auto it = tr.find(key);
    if (it != tr.end()) return it->second;
    StateSet next;
    for (const auto& [i, e] : states_[static_cast<std::size_t>(state)]) {
        if (i < word_.size() && word_[i] == c) next.push_back({i + 1, e});  // match
        if (e < static_cast<std::uint32_t>(max_edits_)) {
            next.push_back({i, e + 1});                            // insertion
            if (i < word_.size()) next.push_back({i + 1, e + 1});  // substitution
        }
    }
    int result = kDead;
    if (!next.empty()) result = intern(close(std::move(next)));
    // Re-fetch: intern may have grown transitions_.
    transitions_[static_cast<std::size_t>(state)][key] = result;
    return result;
}

int LevenshteinAutomaton::accepts(int state) const {
    if (state == kDead) return -1;
    int best = -1;
    for (const auto& [i, e] : states_[static_cast<std::size_t>(state)])
        if (i == word_.size() && (best < 0 || static_cast<int>(e) < best)) best = static_cast<int>(e);
    return best;
}

int LevenshteinAutomaton::distance(std::string_view s) {
    int st = start();
    std::size_t p = 0;
    while (p < s.size() && st != kDead) st = step(st, utf8::decode(s, p));
    return accepts(st);
}

int edit_distance(std::string_view a, std::string_view b) {
    std::u32string x = decode_all(a);
    std::u32string y = decode_all(b);
    std::vector<int> prev(y.size() + 1), cur(y.size() + 1);
    for (std::size_t j = 0; j <= y.size(); ++j) prev[j] = static_cast<int>(j);
    for (std::size_t i = 1; i <= x.size(); ++i) {
        cur[0] = static_cast<int>(i);
        for (std::size_t j = 1; j <= y.size(); ++j) {
            int sub = prev[j - 1] + (x[i - 1] == y[j - 1] ? 0 : 1);
            cur[j] = std::min({sub, prev[j] + 1, cur[j - 1] + 1});
        }
        std::swap(prev, cur);
    }
    return prev[y.size()];
}

}  // namespace tarn
