#include "analysis/tokenizer.h"

#include "analysis/unicode.h"
#include "util/utf8.h"

namespace tarn {

using unicode::CharClass;

namespace {

bool is_word_class(CharClass c) {
    return c == CharClass::Letter || c == CharClass::Digit || c == CharClass::Mark;
}

bool is_apostrophe(char32_t cp) {
    return cp == U'\'' || cp == 0x2019;
}

}  // namespace

void Tokenizer::tokenize(std::string_view text, std::vector<Token>& out, std::uint32_t first_position,
                         std::uint32_t base_offset) {
    std::uint32_t position = first_position;
    std::size_t pos = 0;
    std::size_t n = text.size();

    // State for the current word.
    bool in_word = false;
    std::size_t word_start = 0;
    std::size_t word_end = 0;
    std::string word;
    CharClass last_class = CharClass::Other;

    auto flush = [&]() {
        if (!in_word) return;
        out.push_back(Token{word, position++, static_cast<std::uint32_t>(base_offset + word_start),
                            static_cast<std::uint32_t>(base_offset + word_end)});
        word.clear();
        in_word = false;
    };

    while (pos < n) {
        std::size_t start = pos;
        char32_t cp = utf8::decode(text, pos);
        CharClass cls = unicode::classify(cp);

        if (cls == CharClass::Ideograph) {
            flush();
            out.push_back(Token{std::string(text.substr(start, pos - start)), position++,
                                static_cast<std::uint32_t>(base_offset + start),
                                static_cast<std::uint32_t>(base_offset + pos)});
            last_class = CharClass::Other;
            continue;
        }
        if (is_word_class(cls)) {
            if (cls == CharClass::Mark && !in_word) continue;  // leading mark: ignore
            if (!in_word) {
                in_word = true;
                word_start = start;
            }
            word.append(text.substr(start, pos - start));
            word_end = pos;
            if (cls != CharClass::Mark) last_class = cls;
            continue;
        }
        // Possible joiner inside a word: look at the next code point.
        if (in_word && pos < n) {
            std::size_t look = pos;
            char32_t next = utf8::decode(text, look);
            CharClass next_class = unicode::classify(next);
            bool join = false;
            if (is_apostrophe(cp) && last_class == CharClass::Letter && next_class == CharClass::Letter) join = true;
            if ((cp == U'.' || cp == U',') && last_class == CharClass::Digit && next_class == CharClass::Digit)
                join = true;
            if (join) {
                word.push_back(is_apostrophe(cp) ? '\'' : static_cast<char>(cp));
                continue;
            }
        }
        flush();
        last_class = CharClass::Other;
    }
    flush();
}

}  // namespace tarn
