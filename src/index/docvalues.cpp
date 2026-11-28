#include "index/docvalues.h"

#include <algorithm>
#include <cstring>

#include "util/bytes.h"

namespace tarn {

namespace {
std::uint32_t rd32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) | static_cast<std::uint32_t>(p[1]) << 8 |
           static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[3]) << 24;
}
}  // namespace

void write_doc_values(fs::FileWriter& out, std::uint32_t doc_count, const std::vector<DocValuesColumn>& columns) {
    ByteWriter w;
    w.put_u32(doc_count);
    w.put_u32(static_cast<std::uint32_t>(columns.size()));
    for (const auto& c : columns) {
        w.put_u32(c.field);
        w.put_u8(static_cast<std::uint8_t>(c.type));
        if (c.type == DocValuesType::Keyword) {
            std::vector<std::string_view> vals;
            for (const auto& v : c.keywords)
                if (v) vals.push_back(*v);
            std::sort(vals.begin(), vals.end());
            vals.erase(std::unique(vals.begin(), vals.end()), vals.end());
            w.put_u32(static_cast<std::uint32_t>(vals.size()));
            std::uint32_t off = 0;
            for (auto v : vals) {
                w.put_u32(off);
                off += static_cast<std::uint32_t>(v.size());
            }
            w.put_u32(off);
            for (auto v : vals) w.put_bytes(v);
            // Pad to 8 bytes so the packed ordinals are word aligned.
            while (w.size() % 8) w.put_u8(0);
            int bits = packed::width_for(vals.size());
            w.put_u32(static_cast<std::uint32_t>(bits));
            w.put_u32(0);
            std::vector<std::uint64_t> ords(doc_count, 0);
            for (std::uint32_t d = 0; d < doc_count && d < c.keywords.size(); ++d) {
                if (!c.keywords[d]) continue;
                auto it = std::lower_bound(vals.begin(), vals.end(), std::string_view(*c.keywords[d]));
                ords[d] = static_cast<std::uint64_t>(it - vals.begin()) + 1;
            }
            packed::write(ords, bits, w);
        } else {
            std::vector<unsigned char> present((doc_count + 7) / 8, 0);
            for (std::uint32_t d = 0; d < doc_count && d < c.numbers.size(); ++d)
                if (c.numbers[d]) present[d >> 3] |= static_cast<unsigned char>(1u << (d & 7));
            w.put_bytes(present.data(), present.size());
            for (std::uint32_t d = 0; d < doc_count; ++d)
                w.put_f64(d < c.numbers.size() && c.numbers[d] ? *c.numbers[d] : 0.0);
        }
    }
    out.write(w.data());
}

DocValuesReader::DocValuesReader(const unsigned char* file_data, std::size_t body_end) {
    // The header is 12 bytes; pad so that body offsets stay word aligned
    // relative to the start of the body.
    const unsigned char* body = file_data + fs::kHeaderSize;
    std::size_t n = body_end - fs::kHeaderSize;
    ByteReader r(body, n);
    docs_ = r.get_u32();
    std::uint32_t ncols = r.get_u32();
    if (ncols > 65536) throw CorruptionError("docvalues: too many columns");
    for (std::uint32_t i = 0; i < ncols; ++i) {
        std::uint32_t field = r.get_u32();
        auto type = static_cast<DocValuesType>(r.get_u8());
        if (type == DocValuesType::Keyword) {
            KeywordValues kv;
            kv.docs_ = docs_;
            kv.nvalues_ = r.get_u32();
            if (kv.nvalues_ > docs_) throw CorruptionError("docvalues: too many values");
            std::size_t off_bytes = (static_cast<std::size_t>(kv.nvalues_) + 1) * 4;
            kv.offsets_ = r.cur();
            r.skip(off_bytes);
            std::uint32_t total = rd32(kv.offsets_ + kv.nvalues_ * 4ull);
            kv.strings_ = r.cur();
            kv.strings_len_ = total;
            r.skip(total);
            while (r.pos() % 8) r.skip(1);
            kv.bits_ = static_cast<int>(r.get_u32());
            r.get_u32();
            if (kv.bits_ > 33) throw CorruptionError("docvalues: bad ordinal width");
            kv.ords_ = r.cur();
            r.skip(packed::bytes_for(docs_, kv.bits_));
            kw_[field] = kv;
        } else if (type == DocValuesType::Numeric) {
            NumericValues nv;
            nv.docs_ = docs_;
            nv.present_ = r.cur();
            r.skip((docs_ + 7) / 8);
            nv.values_ = r.cur();
            r.skip(static_cast<std::size_t>(docs_) * 8);
            num_[field] = nv;
        } else {
            throw CorruptionError("docvalues: unknown column type");
        }
    }
}

std::string_view KeywordValues::value(std::uint32_t o) const {
    if (o >= nvalues_) throw Error("docvalues: ordinal out of range");
    std::uint32_t a = rd32(offsets_ + o * 4ull);
    std::uint32_t b = rd32(offsets_ + (o + 1) * 4ull);
    if (a > b || b > strings_len_) throw CorruptionError("docvalues: bad value offsets");
    return std::string_view(reinterpret_cast<const char*>(strings_) + a, b - a);
}

std::uint32_t KeywordValues::lower_bound(std::string_view v) const {
    std::uint32_t lo = 0;
    std::uint32_t hi = nvalues_;
    while (lo < hi) {
        std::uint32_t mid = lo + (hi - lo) / 2;
        if (value(mid) < v)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

std::int64_t KeywordValues::find(std::string_view v) const {
    std::uint32_t o = lower_bound(v);
    if (o < nvalues_ && value(o) == v) return o;
    return -1;
}

double NumericValues::get(DocId doc) const {
    std::uint64_t bits = 0;
    const unsigned char* p = values_ + static_cast<std::size_t>(doc) * 8;
    for (int k = 0; k < 8; ++k) bits |= static_cast<std::uint64_t>(p[k]) << (8 * k);
    double d;
    std::memcpy(&d, &bits, 8);
    return d;
}

const KeywordValues* DocValuesReader::keyword(std::uint32_t field) const {
    auto it = kw_.find(field);
    return it == kw_.end() ? nullptr : &it->second;
}

const NumericValues* DocValuesReader::numeric(std::uint32_t field) const {
    auto it = num_.find(field);
    return it == num_.end() ? nullptr : &it->second;
}

void DocValuesReader::verify() const {
    for (const auto& [f, kv] : kw_) {
        for (std::uint32_t o = 0; o + 1 < kv.value_count(); ++o)
            if (!(kv.value(o) < kv.value(o + 1))) throw CorruptionError("docvalues: values not sorted");
        for (DocId d = 0; d < docs_; ++d)
            if (kv.ord(d) >= static_cast<std::int64_t>(kv.value_count()))
                throw CorruptionError("docvalues: ordinal out of range");
    }
}

}  // namespace tarn
