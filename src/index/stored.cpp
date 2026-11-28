#include "index/stored.h"

#include <algorithm>

#include "util/bytes.h"
#include "util/lz.h"

namespace tarn {

void StoredWriter::add(std::string_view doc) {
    buf_.append(doc);
    lens_.push_back(static_cast<std::uint32_t>(doc.size()));
    ++count_;
    if (buf_.size() >= kChunkBytes) flush_chunk();
}

void StoredWriter::flush_chunk() {
    if (lens_.empty()) return;
    index_.emplace_back(chunk_first_, out_.offset());
    ByteWriter w;
    w.put_varint(lens_.size());
    for (auto l : lens_) w.put_varint(l);
    std::string comp = lz::compress(buf_);
    w.put_varint(buf_.size());
    w.put_varint(comp.size());
    w.put_bytes(comp);
    out_.write(w.data());
    chunk_first_ += static_cast<std::uint32_t>(lens_.size());
    buf_.clear();
    lens_.clear();
}

void StoredWriter::finish() {
    flush_chunk();
    std::uint64_t index_start = out_.offset();
    ByteWriter w;
    w.put_varint(count_);
    w.put_varint(index_.size());
    for (auto& [first, off] : index_) {
        w.put_varint(first);
        w.put_varint(off);
    }
    w.put_u64(index_start);
    out_.write(w.data());
}

StoredReader::StoredReader(const unsigned char* file_data, std::size_t body_end) : data_(file_data), end_(body_end) {
    if (end_ < fs::kHeaderSize + 8) throw CorruptionError("stored file too short");
    ByteReader tail(data_ + end_ - 8, 8);
    std::uint64_t index_start = tail.get_u64();
    if (index_start < fs::kHeaderSize || index_start > end_ - 8) throw CorruptionError("stored index out of range");
    ByteReader r(data_ + index_start, end_ - 8 - index_start);
    count_ = r.get_varint32();
    std::uint64_t n = r.get_varint();
    if (n > count_ + 1ull) throw CorruptionError("stored: bad chunk count");
    for (std::uint64_t i = 0; i < n; ++i) {
        Chunk c;
        c.first = r.get_varint32();
        c.offset = r.get_varint();
        if (c.offset >= index_start || (!chunks_.empty() && c.first <= chunks_.back().first))
            throw CorruptionError("stored: bad chunk entry");
        chunks_.push_back(c);
    }
}

void StoredReader::read_chunk(std::size_t c, std::string& data, std::vector<std::size_t>& offsets) const {
    std::uint64_t off = chunks_[c].offset;
    ByteReader r(data_ + off, end_ - off);
    std::uint64_t n = r.get_varint();
    if (n > 1u << 24) throw CorruptionError("stored: chunk too large");
    offsets.assign(1, 0);
    std::uint64_t total = 0;
    for (std::uint64_t i = 0; i < n; ++i) {
        total += r.get_varint();
        offsets.push_back(static_cast<std::size_t>(total));
    }
    std::uint64_t raw = r.get_varint();
    std::uint64_t comp = r.get_varint();
    if (raw != total || raw > (1u << 30)) throw CorruptionError("stored: chunk size mismatch");
    data = lz::decompress(r.get_bytes(static_cast<std::size_t>(comp)), static_cast<std::size_t>(raw));
}

std::string StoredReader::get(DocId doc) const {
    if (doc >= count_) throw Error("stored: doc id out of range");
    auto it =
        std::upper_bound(chunks_.begin(), chunks_.end(), doc, [](DocId d, const Chunk& c) { return d < c.first; });
    if (it == chunks_.begin()) throw CorruptionError("stored: no chunk for doc");
    std::size_t c = static_cast<std::size_t>(it - chunks_.begin()) - 1;
    std::lock_guard<std::mutex> lk(mu_);
    if (cached_ != c) {
        cached_ = static_cast<std::size_t>(-1);
        read_chunk(c, cache_, cache_offsets_);
        cached_ = c;
    }
    std::size_t i = doc - chunks_[c].first;
    if (i + 1 >= cache_offsets_.size()) throw CorruptionError("stored: doc missing from chunk");
    return cache_.substr(cache_offsets_[i], cache_offsets_[i + 1] - cache_offsets_[i]);
}

void StoredReader::verify() const {
    std::string data;
    std::vector<std::size_t> offsets;
    std::uint64_t total = 0;
    for (std::size_t c = 0; c < chunks_.size(); ++c) {
        read_chunk(c, data, offsets);
        std::size_t n = offsets.size() - 1;
        std::uint32_t next_first = c + 1 < chunks_.size() ? chunks_[c + 1].first : count_;
        if (n != next_first - chunks_[c].first) throw CorruptionError("stored: chunk doc count mismatch");
        total += n;
    }
    if (total != count_) throw CorruptionError("stored: total doc count mismatch");
}

}  // namespace tarn
