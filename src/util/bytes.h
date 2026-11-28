#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "util/error.h"

namespace tarn {

// Append-only little-endian byte buffer with varint helpers.
class ByteWriter {
public:
    void put_u8(std::uint8_t v) { buf_.push_back(static_cast<char>(v)); }
    void put_u16(std::uint16_t v) { put_fixed(v, 2); }
    void put_u32(std::uint32_t v) { put_fixed(v, 4); }
    void put_u64(std::uint64_t v) { put_fixed(v, 8); }
    void put_f64(double d) {
        std::uint64_t v;
        std::memcpy(&v, &d, 8);
        put_u64(v);
    }
    void put_varint(std::uint64_t v) {
        while (v >= 0x80) {
            buf_.push_back(static_cast<char>((v & 0x7F) | 0x80));
            v >>= 7;
        }
        buf_.push_back(static_cast<char>(v));
    }
    // Zig-zag encoded signed varint.
    void put_svarint(std::int64_t v) {
        put_varint((static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63));
    }
    void put_bytes(const void* p, std::size_t n) { buf_.append(static_cast<const char*>(p), n); }
    void put_bytes(std::string_view s) { buf_.append(s.data(), s.size()); }
    // Length-prefixed string.
    void put_string(std::string_view s) {
        put_varint(s.size());
        put_bytes(s);
    }

    std::size_t size() const { return buf_.size(); }
    const std::string& data() const { return buf_; }
    std::string& data() { return buf_; }
    void clear() { buf_.clear(); }

private:
    void put_fixed(std::uint64_t v, int n) {
        for (int i = 0; i < n; ++i) buf_.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    }
    std::string buf_;
};

// Bounds-checked reader over a byte range. Reading past the end throws
// CorruptionError so that damaged files cannot cause out-of-bounds reads.
class ByteReader {
public:
    ByteReader() = default;
    ByteReader(const void* p, std::size_t n) : p_(static_cast<const unsigned char*>(p)), n_(n) {}
    explicit ByteReader(std::string_view s) : ByteReader(s.data(), s.size()) {}

    std::uint8_t get_u8() {
        need(1);
        return p_[pos_++];
    }
    std::uint16_t get_u16() { return static_cast<std::uint16_t>(get_fixed(2)); }
    std::uint32_t get_u32() { return static_cast<std::uint32_t>(get_fixed(4)); }
    std::uint64_t get_u64() { return get_fixed(8); }
    double get_f64() {
        std::uint64_t v = get_u64();
        double d;
        std::memcpy(&d, &v, 8);
        return d;
    }
    std::uint64_t get_varint() {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            need(1);
            std::uint8_t b = p_[pos_++];
            v |= static_cast<std::uint64_t>(b & 0x7F) << shift;
            if (!(b & 0x80)) return v;
        }
        throw CorruptionError("varint too long");
    }
    std::uint32_t get_varint32() {
        std::uint64_t v = get_varint();
        if (v > 0xFFFFFFFFull) throw CorruptionError("varint32 overflow");
        return static_cast<std::uint32_t>(v);
    }
    std::int64_t get_svarint() {
        std::uint64_t v = get_varint();
        return static_cast<std::int64_t>((v >> 1) ^ (~(v & 1) + 1));
    }
    std::string_view get_bytes(std::size_t n) {
        need(n);
        std::string_view s(reinterpret_cast<const char*>(p_ + pos_), n);
        pos_ += n;
        return s;
    }
    std::string_view get_string() { return get_bytes(static_cast<std::size_t>(get_varint())); }
    void skip(std::size_t n) {
        need(n);
        pos_ += n;
    }

    std::size_t pos() const { return pos_; }
    void seek(std::size_t pos) {
        if (pos > n_) throw CorruptionError("seek past end");
        pos_ = pos;
    }
    std::size_t size() const { return n_; }
    std::size_t remaining() const { return n_ - pos_; }
    bool eof() const { return pos_ >= n_; }
    const unsigned char* cur() const { return p_ + pos_; }
    const unsigned char* base() const { return p_; }

private:
    void need(std::size_t k) const {
        if (k > n_ - pos_) throw CorruptionError("read past end of buffer");
    }
    std::uint64_t get_fixed(int n) {
        need(static_cast<std::size_t>(n));
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(p_[pos_ + static_cast<std::size_t>(i)]) << (8 * i);
        pos_ += static_cast<std::size_t>(n);
        return v;
    }
    const unsigned char* p_ = nullptr;
    std::size_t n_ = 0;
    std::size_t pos_ = 0;
};

}  // namespace tarn
