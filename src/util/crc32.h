#pragma once

#include <cstddef>
#include <cstdint>

namespace tarn {

// CRC-32C (Castagnoli polynomial), software slicing-by-8.
std::uint32_t crc32c(const void* data, std::size_t len, std::uint32_t crc = 0);

}  // namespace tarn
