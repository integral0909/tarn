#pragma once

#include <string>
#include <string_view>

namespace tarn::lz {

// A small LZ77 compressor in the style of the LZ4 block format:
//   token = (literal length << 4) | (match length - 4)
//   [extra literal length bytes] literals [offset u16] [extra match bytes]
// Lengths of 15 continue in following bytes (255 = keep going).
// The last sequence has literals only.
std::string compress(std::string_view in);

// Decompresses into exactly expected_size bytes. Throws CorruptionError on
// malformed input or size mismatch.
std::string decompress(std::string_view in, std::size_t expected_size);

}  // namespace tarn::lz
