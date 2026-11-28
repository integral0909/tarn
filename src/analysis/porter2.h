#pragma once

#include <string>
#include <string_view>

namespace tarn {

// The Porter2 ("Snowball English") stemming algorithm.
//
// Input is expected to be lower case. Words that contain characters other
// than a-z and the apostrophe are returned unchanged.
std::string porter2_stem(std::string_view word);

}  // namespace tarn
