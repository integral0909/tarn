#include "analysis/unicode.h"

#include <algorithm>

#include "analysis/unicode_data.h"
#include "util/utf8.h"

namespace tarn::unicode {

using namespace unicode_data;

CharClass classify(char32_t cp) {
    if (cp < 0x80) {
        if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) return CharClass::Letter;
        if (cp >= '0' && cp <= '9') return CharClass::Digit;
        return CharClass::Other;
    }
    const ClassRange* begin = kClassRanges;
    const ClassRange* end = kClassRanges + kClassRangeCount;
    const ClassRange* it = std::upper_bound(begin, end, static_cast<std::uint32_t>(cp),
                                            [](std::uint32_t v, const ClassRange& r) { return v < r.lo; });
    if (it == begin) return CharClass::Other;
    --it;
    if (cp > it->hi) return CharClass::Other;
    return static_cast<CharClass>(it->klass);
}

char32_t fold_case(char32_t cp) {
    if (cp < 0x80) return (cp >= 'A' && cp <= 'Z') ? cp + 32 : cp;
    const FoldPair* begin = kCaseFolds;
    const FoldPair* end = kCaseFolds + kCaseFoldCount;
    const FoldPair* it = std::lower_bound(begin, end, static_cast<std::uint32_t>(cp),
                                          [](const FoldPair& p, std::uint32_t v) { return p.from < v; });
    if (it != end && it->from == cp) return it->to;
    return cp;
}

bool fold_accent(char32_t cp, std::u32string& out) {
    if (cp < 0xC0) {
        out.push_back(cp);
        return false;
    }
    const AccentFold* begin = kAccentFolds;
    const AccentFold* end = kAccentFolds + kAccentFoldCount;
    const AccentFold* it = std::lower_bound(begin, end, static_cast<std::uint32_t>(cp),
                                            [](const AccentFold& p, std::uint32_t v) { return p.from < v; });
    if (it != end && it->from == cp) {
        // Keep the case of the replacement consistent with folded input.
        out.push_back(fold_case(it->to[0]));
        if (it->to[1]) out.push_back(fold_case(it->to[1]));
        return true;
    }
    if (classify(cp) == CharClass::Mark) return true;  // drop stray combining marks
    out.push_back(cp);
    return false;
}

std::string fold_case(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    while (pos < s.size()) utf8::encode(fold_case(utf8::decode(s, pos)), out);
    return out;
}

std::string fold_accents(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::u32string tmp;
    std::size_t pos = 0;
    while (pos < s.size()) {
        tmp.clear();
        fold_accent(utf8::decode(s, pos), tmp);
        for (char32_t c : tmp) utf8::encode(c, out);
    }
    return out;
}

}  // namespace tarn::unicode
