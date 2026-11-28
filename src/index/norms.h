#pragma once

#include <cstdint>

#include "util/bitmap.h"

namespace tarn {

// Read view over the bit-packed field lengths of one field in one segment.
struct NormsView {
    const unsigned char* base = nullptr;
    int bits = 0;
    std::uint32_t n = 0;

    // Field length (token count) of doc; 1 when no norms are stored.
    std::uint32_t get(std::uint32_t doc) const {
        if (!base) return 1;
        if (doc >= n) return 1;
        return static_cast<std::uint32_t>(packed::get(base, bits, doc));
    }
};

}  // namespace tarn
