#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace tarn::unicode {

enum class CharClass : std::uint8_t { Other = 0, Letter = 1, Digit = 2, Mark = 3, Ideograph = 4 };

CharClass classify(char32_t cp);

// Simple (one to one) case folding. Covers Latin, Greek and Cyrillic.
char32_t fold_case(char32_t cp);

// Appends the accent-free form of cp to out. Letters without a mapping are
// appended unchanged. Returns true if a mapping was applied.
bool fold_accent(char32_t cp, std::u32string& out);

// Convenience helpers on UTF-8 strings.
std::string fold_case(std::string_view s);
std::string fold_accents(std::string_view s);

}  // namespace tarn::unicode
