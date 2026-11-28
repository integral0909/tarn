#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tarn {

struct Token {
    std::string text;        // raw token text (UTF-8, not yet normalized)
    std::uint32_t position;  // token index in the field value
    std::uint32_t start;     // byte offset of the first byte
    std::uint32_t end;       // byte offset one past the last byte
};

// Splits text into word tokens.
//
// A word is a run of letters, digits and combining marks. An apostrophe
// between two letters stays inside the word ("don't"), and '.' or ','
// between two digits stays inside a number ("3.14"). Han ideographs and
// kana become one token per character.
class Tokenizer {
public:
    static void tokenize(std::string_view text, std::vector<Token>& out, std::uint32_t first_position = 0,
                         std::uint32_t base_offset = 0);
};

}  // namespace tarn
