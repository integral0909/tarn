#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace tarn::utf8 {

constexpr char32_t kReplacement = 0xFFFD;

// Decodes one code point starting at s[pos]. Advances pos past the sequence.
// Invalid or truncated sequences yield U+FFFD and advance by one byte.
char32_t decode(std::string_view s, std::size_t& pos);

// Appends the UTF-8 encoding of cp. Surrogates and values above U+10FFFF
// are replaced with U+FFFD.
void encode(char32_t cp, std::string& out);

// True when s is well-formed UTF-8 (no overlongs, no surrogates).
bool valid(std::string_view s);

// Replaces every invalid sequence with U+FFFD.
std::string sanitize(std::string_view s);

// Number of code points in s (invalid bytes count as one each).
std::size_t length(std::string_view s);

}  // namespace tarn::utf8
