#pragma once

#include <cstddef>
#include <cstdint>

#include "util/bytes.h"

namespace tarn::bitpack {

constexpr int kBlockSize = 128;

// Number of bits needed to represent v (0 for v == 0).
inline int bits_needed(std::uint32_t v) {
    return v == 0 ? 0 : 32 - __builtin_clz(v);
}

// Maximum bit width over n values.
int max_bits(const std::uint32_t* v, std::size_t n);

// Bytes used by a packed block of kBlockSize values at the given width.
constexpr std::size_t packed_size(int bits) {
    return static_cast<std::size_t>(bits) * kBlockSize / 8;
}

// Packs exactly kBlockSize values, each < 2^bits, little-endian bit order.
void pack(const std::uint32_t* in, int bits, ByteWriter& out);

// Unpacks exactly kBlockSize values. src must have packed_size(bits) bytes.
void unpack(const unsigned char* src, int bits, std::uint32_t* out);

}  // namespace tarn::bitpack
