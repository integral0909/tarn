#include "util/lz.h"

#include <cstdint>
#include <cstring>
#include <vector>

#include "util/error.h"

namespace tarn::lz {

namespace {

constexpr int kMinMatch = 4;
constexpr int kHashBits = 12;
constexpr std::size_t kMaxOffset = 65535;

inline std::uint32_t read32(const char* p) {
    std::uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

inline std::uint32_t hash(std::uint32_t v) {
    return (v * 2654435761u) >> (32 - kHashBits);
}

void put_length(std::string& out, std::size_t len) {
    while (len >= 255) {
        out.push_back(static_cast<char>(255));
        len -= 255;
    }
    out.push_back(static_cast<char>(len));
}

void emit(std::string& out, const char* lit, std::size_t lit_len, std::size_t match_len, std::size_t offset) {
    std::size_t ml = match_len ? match_len - kMinMatch : 0;
    unsigned char token = static_cast<unsigned char>(((lit_len >= 15 ? 15 : lit_len) << 4) | (ml >= 15 ? 15 : ml));
    out.push_back(static_cast<char>(token));
    if (lit_len >= 15) put_length(out, lit_len - 15);
    out.append(lit, lit_len);
    if (match_len) {
        out.push_back(static_cast<char>(offset & 0xFF));
        out.push_back(static_cast<char>(offset >> 8));
        if (ml >= 15) put_length(out, ml - 15);
    }
}

}  // namespace

std::string compress(std::string_view in) {
    std::string out;
    out.reserve(in.size() / 2 + 16);
    const char* base = in.data();
    std::size_t n = in.size();
    // Reused per thread; clearing 16 KB is cheaper than allocating.
    thread_local std::vector<std::int64_t> table;
    table.assign(1u << kHashBits, -1);
    std::size_t anchor = 0;
    std::size_t i = 0;
    while (n >= kMinMatch && i + kMinMatch <= n) {
        std::uint32_t v = read32(base + i);
        std::uint32_t h = hash(v);
        std::int64_t cand = table[h];
        table[h] = static_cast<std::int64_t>(i);
        if (cand >= 0 && i - static_cast<std::size_t>(cand) <= kMaxOffset && read32(base + cand) == v) {
            std::size_t c = static_cast<std::size_t>(cand);
            std::size_t len = kMinMatch;
            while (i + len < n && base[c + len] == base[i + len]) ++len;
            // Extend backwards over pending literals.
            while (i > anchor && c > 0 && base[i - 1] == base[c - 1]) {
                --i;
                --c;
                ++len;
            }
            emit(out, base + anchor, i - anchor, len, i - c);
            // Insert a few positions inside the match to help later matches.
            std::size_t end = i + len;
            for (std::size_t k = i + 1; k + kMinMatch <= n && k < end; k += 3)
                table[hash(read32(base + k))] = static_cast<std::int64_t>(k);
            i = end;
            anchor = i;
            continue;
        }
        ++i;
    }
    emit(out, base + anchor, n - anchor, 0, 0);
    return out;
}

std::string decompress(std::string_view in, std::size_t expected_size) {
    // The output has some slack at the end so that short copies can move
    // 16 bytes at a time; it is trimmed before returning.
    constexpr std::size_t kSlack = 32;
    std::string out;
    out.resize(expected_size + kSlack);
    std::size_t op = 0;
    std::size_t ip = 0;
    const auto* src = reinterpret_cast<const unsigned char*>(in.data());
    std::size_t n = in.size();
    auto read_len = [&](std::size_t base_len) {
        std::size_t len = base_len;
        if (base_len == 15) {
            for (;;) {
                if (ip >= n) throw CorruptionError("lz: truncated length");
                unsigned char b = src[ip++];
                len += b;
                if (len > expected_size + 15) throw CorruptionError("lz: length too large");
                if (b != 255) break;
            }
        }
        return len;
    };
    char* base = out.data();
    while (ip < n) {
        unsigned char token = src[ip++];
        std::size_t lit = read_len(token >> 4);
        if (lit > n - ip || lit > expected_size - op) throw CorruptionError("lz: literal overrun");
        if (lit <= 16 && n - ip >= 16)
            std::memcpy(base + op, src + ip, 16);
        else
            std::memcpy(base + op, src + ip, lit);
        op += lit;
        ip += lit;
        if (ip >= n) {
            if ((token & 15) != 0) throw CorruptionError("lz: missing match offset");
            break;
        }
        if (n - ip < 2) throw CorruptionError("lz: truncated offset");
        std::size_t offset = src[ip] | (static_cast<std::size_t>(src[ip + 1]) << 8);
        ip += 2;
        std::size_t mlen = read_len(token & 15) + kMinMatch;
        if (offset == 0 || offset > op) throw CorruptionError("lz: bad match offset");
        if (mlen > expected_size - op) throw CorruptionError("lz: match overrun");
        char* dst = base + op;
        const char* from = dst - offset;
        if (offset >= 16) {
            for (std::size_t k = 0; k < mlen; k += 16) std::memcpy(dst + k, from + k, 16);
        } else if (offset >= 8) {
            for (std::size_t k = 0; k < mlen; k += 8) std::memcpy(dst + k, from + k, 8);
        } else {
            for (std::size_t k = 0; k < mlen; ++k) dst[k] = from[k];  // overlapping copy repeats the pattern
        }
        op += mlen;
    }
    if (op != expected_size) throw CorruptionError("lz: size mismatch");
    out.resize(expected_size);
    return out;
}

}  // namespace tarn::lz
