#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "util/bytes.h"

namespace tarn {

// Fixed-size bit set.
class Bitmap {
public:
    Bitmap() = default;
    explicit Bitmap(std::uint32_t n) : n_(n), words_((n + 63) / 64, 0) {}

    std::uint32_t size() const { return n_; }
    bool test(std::uint32_t i) const { return i < n_ && ((words_[i >> 6] >> (i & 63)) & 1); }
    // Returns true if the bit was newly set.
    bool set(std::uint32_t i) {
        std::uint64_t m = 1ull << (i & 63);
        bool was = words_[i >> 6] & m;
        words_[i >> 6] |= m;
        if (!was) ++count_;
        return !was;
    }
    std::uint32_t count() const { return count_; }
    bool any() const { return count_ > 0; }

    void serialize(ByteWriter& w) const {
        w.put_u32(n_);
        w.put_u32(count_);
        for (auto x : words_) w.put_u64(x);
    }
    static Bitmap deserialize(ByteReader& r) {
        Bitmap b;
        b.n_ = r.get_u32();
        std::uint32_t c = r.get_u32();
        b.words_.resize((b.n_ + 63) / 64);
        for (auto& x : b.words_) x = r.get_u64();
        std::uint32_t real = 0;
        for (auto x : b.words_) real += static_cast<std::uint32_t>(__builtin_popcountll(x));
        if (real != c) throw CorruptionError("bitmap count mismatch");
        b.count_ = c;
        return b;
    }
    bool operator==(const Bitmap& o) const { return n_ == o.n_ && words_ == o.words_; }

private:
    std::uint32_t n_ = 0;
    std::uint32_t count_ = 0;
    std::vector<std::uint64_t> words_;
};

// Bit-packed array of unsigned integers with a fixed width, random access.
namespace packed {

inline int width_for(std::uint64_t max_value) {
    return max_value == 0 ? 0 : 64 - __builtin_clzll(max_value);
}

inline void write(const std::vector<std::uint64_t>& vals, int bits, ByteWriter& w) {
    std::uint64_t acc = 0;
    int filled = 0;
    for (auto v : vals) {
        for (int done = 0; done < bits;) {
            int take = std::min(bits - done, 64 - filled);
            std::uint64_t chunk = (v >> done) & (take == 64 ? ~0ull : ((1ull << take) - 1));
            acc |= chunk << filled;
            filled += take;
            done += take;
            if (filled == 64) {
                w.put_u64(acc);
                acc = 0;
                filled = 0;
            }
        }
    }
    if (filled) w.put_u64(acc);
}

inline std::size_t bytes_for(std::size_t n, int bits) {
    return (n * static_cast<std::size_t>(bits) + 63) / 64 * 8;
}

// Reads value i from a buffer produced by write(). The caller checks bounds.
inline std::uint64_t get(const unsigned char* base, int bits, std::size_t i) {
    if (bits == 0) return 0;
    std::size_t bit = i * static_cast<std::size_t>(bits);
    std::uint64_t v = 0;
    int got = 0;
    while (got < bits) {
        std::size_t word = bit >> 6;
        int off = static_cast<int>(bit & 63);
        std::uint64_t w = 0;
        for (int k = 0; k < 8; ++k)
            w |= static_cast<std::uint64_t>(base[word * 8 + static_cast<std::size_t>(k)]) << (8 * k);
        int take = std::min(bits - got, 64 - off);
        std::uint64_t chunk = (w >> off) & (take == 64 ? ~0ull : ((1ull << take) - 1));
        v |= chunk << got;
        got += take;
        bit += static_cast<std::size_t>(take);
    }
    return v;
}

}  // namespace packed
}  // namespace tarn
