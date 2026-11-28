#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace tarn {

// Levenshtein automaton for one query word and a maximum edit distance
// (insertions, deletions, substitutions; code point based).
//
// It is a DFA built lazily from the classic NFA whose states are
// (characters consumed, edits used). DFA states are the sets of NFA
// states, normalized so that equivalent sets share one id.
class LevenshteinAutomaton {
public:
    static constexpr int kDead = -1;

    LevenshteinAutomaton(std::string_view word, int max_edits);

    int start() const { return 0; }
    // Next state after reading code point c (kDead when no match is possible).
    int step(int state, char32_t c);
    // Edit distance if state accepts, or -1.
    int accepts(int state) const;
    bool can_match(int state) const { return state != kDead; }

    // Runs the automaton over a UTF-8 string; returns the distance or -1.
    int distance(std::string_view s);

    std::size_t state_count() const { return states_.size(); }

private:
    using NfaState = std::pair<std::uint32_t, std::uint32_t>;  // (offset, edits)
    using StateSet = std::vector<NfaState>;
    int intern(StateSet s);
    StateSet close(StateSet s) const;

    std::u32string word_;
    int max_edits_;
    std::vector<StateSet> states_;
    std::map<StateSet, int> ids_;
    // transitions_[state] maps a code point (or the "other" key) to a state.
    std::vector<std::map<char32_t, int>> transitions_;
    static constexpr char32_t kOther = 0xFFFFFFFF;
};

// Plain dynamic programming edit distance (for tests and highlighting).
int edit_distance(std::string_view a, std::string_view b);

}  // namespace tarn
