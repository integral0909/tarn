#include "analysis/porter2.h"

#include <array>
#include <cstring>
#include <utility>

namespace tarn {
namespace {

bool is_v(char c) {
    return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y';
}

bool is_v_wxy(char c) {
    return is_v(c) || c == 'w' || c == 'x' || c == 'Y';
}

bool is_valid_li(char c) {
    return std::strchr("cdeghkmnrt", c) != nullptr && c != '\0';
}

bool is_double(const std::string& w) {
    if (w.size() < 2) return false;
    char a = w[w.size() - 1];
    if (a != w[w.size() - 2]) return false;
    return std::strchr("bdfgmnprt", a) != nullptr;
}

bool ends(const std::string& w, std::string_view s) {
    return w.size() >= s.size() && std::string_view(w).substr(w.size() - s.size()) == s;
}

// Returns the longest suffix from list that w ends with, or "" if none.
template <std::size_t N>
std::string_view longest(const std::string& w, const std::array<std::string_view, N>& list) {
    std::string_view best;
    for (auto s : list)
        if (s.size() > best.size() && ends(w, s)) best = s;
    return best;
}

// Short syllable ending at position c (exclusive), per Snowball "shortv".
bool shortv(const std::string& w, std::size_t c) {
    if (c >= 3 && !is_v_wxy(w[c - 1]) && is_v(w[c - 2]) && !is_v(w[c - 3])) return true;
    if (c == 2 && !is_v(w[1]) && is_v(w[0])) return true;
    // "past" counts as short so that "pasted" becomes "paste".
    if (c == 4 && w.compare(0, 4, "past") == 0) return true;
    return false;
}

void replace_suffix(std::string& w, std::size_t suffix_len, std::string_view repl) {
    w.resize(w.size() - suffix_len);
    w.append(repl);
}

struct Regions {
    std::size_t p1;
    std::size_t p2;
};

Regions mark_regions(const std::string& w) {
    std::size_t n = w.size();
    Regions r{n, n};
    std::size_t c = 0;
    static const std::array<std::string_view, 9> prefixes = {"gener", "commun", "arsen", "past", "univers",
                                                             "later", "emerg",  "organ", "inter"};
    bool matched = false;
    std::size_t best = 0;
    for (auto p : prefixes)
        if (w.compare(0, p.size(), p) == 0 && p.size() > best) {
            best = p.size();
            matched = true;
        }
    auto gopast_v_nonv = [&](std::size_t from) -> std::size_t {
        std::size_t i = from;
        while (i < n && !is_v(w[i])) ++i;
        if (i >= n) return std::string::npos;
        ++i;
        while (i < n && is_v(w[i])) ++i;
        if (i >= n) return std::string::npos;
        return i + 1;
    };
    if (matched) {
        c = best;
    } else {
        c = gopast_v_nonv(0);
        if (c == std::string::npos) return r;
    }
    r.p1 = c;
    std::size_t c2 = gopast_v_nonv(c);
    if (c2 != std::string::npos) r.p2 = c2;
    return r;
}

const std::pair<std::string_view, std::string_view>* exception1(std::string_view w) {
    static const std::array<std::pair<std::string_view, std::string_view>, 18> table = {{
        {"skis", "ski"},
        {"skies", "sky"},
        {"dying", "die"},
        {"lying", "lie"},
        {"tying", "tie"},
        {"idly", "idl"},
        {"gently", "gentl"},
        {"ugly", "ugli"},
        {"early", "earli"},
        {"only", "onli"},
        {"singly", "singl"},
        {"sky", "sky"},
        {"news", "news"},
        {"howe", "howe"},
        {"atlas", "atlas"},
        {"cosmos", "cosmos"},
        {"bias", "bias"},
        {"andes", "andes"},
    }};
    for (const auto& e : table)
        if (e.first == w) return &e;
    return nullptr;
}

bool exception2(const std::string& w) {
    static const std::array<std::string_view, 9> list = {"inning",  "outing", "canning", "herring", "earring",
                                                         "proceed", "exceed", "succeed", "evening"};
    for (auto s : list)
        if (w == s) return true;
    return false;
}

void step_1a(std::string& w) {
    if (ends(w, "'s'"))
        w.resize(w.size() - 3);
    else if (ends(w, "'s"))
        w.resize(w.size() - 2);
    else if (ends(w, "'"))
        w.resize(w.size() - 1);

    static const std::array<std::string_view, 6> list = {"sses", "ied", "ies", "s", "us", "ss"};
    std::string_view s = longest(w, list);
    if (s.empty()) return;
    if (s == "sses") {
        replace_suffix(w, 4, "ss");
    } else if (s == "ied" || s == "ies") {
        replace_suffix(w, 3, w.size() - 3 >= 2 ? "i" : "ie");
    } else if (s == "s") {
        // Delete if a vowel occurs before the letter preceding the s.
        if (w.size() < 2) return;
        for (std::size_t i = 0; i + 2 < w.size(); ++i) {
            if (is_v(w[i])) {
                w.resize(w.size() - 1);
                return;
            }
        }
    }
}

void step_1b(std::string& w, const Regions& r) {
    static const std::array<std::string_view, 6> list = {"eed", "eedly", "ed", "edly", "ing", "ingly"};
    std::string_view s = longest(w, list);
    if (s.empty()) return;
    std::size_t start = w.size() - s.size();
    if (s == "eed" || s == "eedly") {
        if (start >= r.p1) replace_suffix(w, s.size(), "ee");
        return;
    }
    bool has_vowel = false;
    for (std::size_t i = 0; i < start; ++i)
        if (is_v(w[i])) {
            has_vowel = true;
            break;
        }
    if (!has_vowel) return;
    // "hying" -> "hie": a single consonant followed by y.
    if ((s == "ing" || s == "ingly") && start == 2 && w[1] == 'y' && !is_v(w[0])) {
        replace_suffix(w, s.size() + 1, "ie");
        return;
    }
    w.resize(start);
    if (ends(w, "at") || ends(w, "bl") || ends(w, "iz")) {
        w.push_back('e');
    } else if (is_double(w)) {
        // Keep the double letter when only one letter precedes it ("add").
        if (w.size() > 3) w.pop_back();
    } else if (w.size() == r.p1 && shortv(w, w.size())) {
        w.push_back('e');
    }
}

void step_1c(std::string& w) {
    std::size_t n = w.size();
    if (n < 3) return;
    char last = w[n - 1];
    if (last != 'y' && last != 'Y') return;
    if (is_v(w[n - 2])) return;
    w[n - 1] = 'i';
}

void step_2(std::string& w, const Regions& r) {
    static const std::array<std::string_view, 25> list = {
        "tional", "enci",  "anci",  "abli",  "entli",   "izer",  "ization", "ational", "ation",
        "ator",   "alism", "aliti", "alli",  "fulness", "ousli", "ousness", "iveness", "iviti",
        "biliti", "bli",   "ogi",   "fulli", "lessli",  "li",    "ogist"};
    std::string_view s = longest(w, list);
    if (s.empty()) return;
    std::size_t start = w.size() - s.size();
    if (start < r.p1) return;
    std::size_t n = s.size();
    if (s == "tional")
        replace_suffix(w, n, "tion");
    else if (s == "enci")
        replace_suffix(w, n, "ence");
    else if (s == "anci")
        replace_suffix(w, n, "ance");
    else if (s == "abli")
        replace_suffix(w, n, "able");
    else if (s == "entli")
        replace_suffix(w, n, "ent");
    else if (s == "izer" || s == "ization")
        replace_suffix(w, n, "ize");
    else if (s == "ational" || s == "ation" || s == "ator")
        replace_suffix(w, n, "ate");
    else if (s == "alism" || s == "aliti" || s == "alli")
        replace_suffix(w, n, "al");
    else if (s == "fulness")
        replace_suffix(w, n, "ful");
    else if (s == "ousli" || s == "ousness")
        replace_suffix(w, n, "ous");
    else if (s == "iveness" || s == "iviti")
        replace_suffix(w, n, "ive");
    else if (s == "biliti" || s == "bli")
        replace_suffix(w, n, "ble");
    else if (s == "ogi") {
        if (start > 0 && w[start - 1] == 'l') replace_suffix(w, n, "og");
    } else if (s == "ogist") {
        if (start > 0 && w[start - 1] == 'l') replace_suffix(w, n, "og");
    } else if (s == "fulli")
        replace_suffix(w, n, "ful");
    else if (s == "lessli")
        replace_suffix(w, n, "less");
    else if (s == "li") {
        if (start > 0 && is_valid_li(w[start - 1])) w.resize(start);
    }
}

void step_3(std::string& w, const Regions& r) {
    static const std::array<std::string_view, 9> list = {"tional", "ational", "alize", "icate", "iciti",
                                                         "ical",   "ful",     "ness",  "ative"};
    std::string_view s = longest(w, list);
    if (s.empty()) return;
    std::size_t start = w.size() - s.size();
    if (start < r.p1) return;
    std::size_t n = s.size();
    if (s == "tional")
        replace_suffix(w, n, "tion");
    else if (s == "ational")
        replace_suffix(w, n, "ate");
    else if (s == "alize")
        replace_suffix(w, n, "al");
    else if (s == "icate" || s == "iciti" || s == "ical")
        replace_suffix(w, n, "ic");
    else if (s == "ful" || s == "ness")
        w.resize(start);
    else if (s == "ative") {
        if (start >= r.p2) w.resize(start);
    }
}

void step_4(std::string& w, const Regions& r) {
    static const std::array<std::string_view, 18> list = {"al",   "ance", "ence",  "er",   "ic",  "able",
                                                          "ible", "ant",  "ement", "ment", "ent", "ism",
                                                          "ate",  "iti",  "ous",   "ive",  "ize", "ion"};
    std::string_view s = longest(w, list);
    if (s.empty()) return;
    std::size_t start = w.size() - s.size();
    if (start < r.p2) return;
    if (s == "ion") {
        if (start > 0 && (w[start - 1] == 's' || w[start - 1] == 't')) w.resize(start);
        return;
    }
    w.resize(start);
}

void step_5(std::string& w, const Regions& r) {
    std::size_t n = w.size();
    if (n == 0) return;
    std::size_t start = n - 1;
    if (w[n - 1] == 'e') {
        if (start >= r.p2 || (start >= r.p1 && !shortv(w, start))) w.resize(start);
    } else if (w[n - 1] == 'l') {
        if (start >= r.p2 && start > 0 && w[start - 1] == 'l') w.resize(start);
    }
}

}  // namespace

std::string porter2_stem(std::string_view input) {
    for (char c : input)
        if (!((c >= 'a' && c <= 'z') || c == '\'')) return std::string(input);

    if (const auto* e = exception1(input)) return std::string(e->second);
    if (input.size() < 3) return std::string(input);

    std::string w(input);
    // Prelude.
    if (!w.empty() && w[0] == '\'') w.erase(0, 1);
    if (!w.empty() && w[0] == 'y') w[0] = 'Y';
    for (std::size_t i = 1; i < w.size(); ++i)
        if (w[i] == 'y' && is_v(w[i - 1])) w[i] = 'Y';

    Regions r = mark_regions(w);

    step_1a(w);
    if (!exception2(w)) {
        step_1b(w, r);
        step_1c(w);
        step_2(w, r);
        step_3(w, r);
        step_4(w, r);
        step_5(w, r);
    }
    for (char& c : w)
        if (c == 'Y') c = 'y';
    return w;
}

}  // namespace tarn
