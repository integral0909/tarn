#include "util/bitpack.h"

#include <array>
#include <cstring>
#include <utility>

namespace tarn::bitpack {

int max_bits(const std::uint32_t* v, std::size_t n) {
    std::uint32_t acc = 0;
    for (std::size_t i = 0; i < n; ++i) acc |= v[i];
    return bits_needed(acc);
}

void pack(const std::uint32_t* in, int bits, ByteWriter& out) {
    if (bits == 0) return;
    std::uint64_t acc = 0;
    int filled = 0;
    unsigned char buf[packed_size(32)];
    std::size_t w = 0;
    std::uint64_t mask = bits == 32 ? 0xFFFFFFFFull : ((1ull << bits) - 1);
    for (int i = 0; i < kBlockSize; ++i) {
        acc |= (static_cast<std::uint64_t>(in[i]) & mask) << filled;
        filled += bits;
        while (filled >= 8) {
            buf[w++] = static_cast<unsigned char>(acc & 0xFF);
            acc >>= 8;
            filled -= 8;
        }
    }
    // kBlockSize * bits is always a multiple of 8, so nothing is left over.
    out.put_bytes(buf, w);
}

namespace {

template <int B>
void unpack_fixed(const unsigned char* src, std::uint32_t* out) {
    constexpr std::uint64_t mask = B == 32 ? 0xFFFFFFFFull : ((1ull << B) - 1);
    std::uint64_t acc = 0;
    int avail = 0;
    std::size_t r = 0;
    for (int i = 0; i < kBlockSize; ++i) {
        while (avail < B) {
            acc |= static_cast<std::uint64_t>(src[r++]) << avail;
            avail += 8;
        }
        out[i] = static_cast<std::uint32_t>(acc & mask);
        acc >>= B;
        avail -= B;
    }
}

using UnpackFn = void (*)(const unsigned char*, std::uint32_t*);

template <std::size_t... I>
constexpr auto make_table(std::index_sequence<I...>) {
    return std::array<UnpackFn, sizeof...(I)>{&unpack_fixed<static_cast<int>(I) + 1>...};
}

}  // namespace

void unpack(const unsigned char* src, int bits, std::uint32_t* out) {
    static constexpr auto table = make_table(std::make_index_sequence<32>{});
    if (bits == 0) {
        std::memset(out, 0, sizeof(std::uint32_t) * kBlockSize);
        return;
    }
    table[static_cast<std::size_t>(bits - 1)](src, out);
}

}  // namespace tarn::bitpack
