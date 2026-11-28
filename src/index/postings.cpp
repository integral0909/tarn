#include "index/postings.h"

#include <algorithm>

#include "util/bitpack.h"

namespace tarn {

namespace {
constexpr std::size_t kBlock = bitpack::kBlockSize;
}

TermMeta PostingsWriter::add(const DocId* docs, const std::uint32_t* freqs, std::size_t n,
                             const std::uint32_t* positions, const NormsView& norms) {
    TermMeta meta;
    meta.df = static_cast<std::uint32_t>(n);
    meta.pst_offset = pst_.offset();
    meta.pos_offset = pos_ ? pos_->offset() : 0;
    for (std::size_t i = 0; i < n; ++i) meta.ttf += freqs[i];

    scratch_.clear();
    blocks_.clear();
    posbuf_.clear();
    std::size_t pos_index = 0;
    std::int64_t prev = -1;
    std::int64_t prev_last = -1;
    std::uint64_t prev_pos_size = 0;
    std::size_t nblocks = (n + kBlock - 1) / kBlock;
    std::uint32_t tmp[kBlock];
    std::uint32_t tmpf[kBlock];
    for (std::size_t b = 0; b < nblocks; ++b) {
        std::size_t start = b * kBlock;
        std::size_t len = std::min(kBlock, n - start);
        std::size_t data_start = blocks_.size();
        std::uint32_t max_tf = 0;
        std::uint32_t min_len = ~0u;
        for (std::size_t i = 0; i < len; ++i) {
            DocId d = docs[start + i];
            max_tf = std::max(max_tf, freqs[start + i]);
            min_len = std::min(min_len, norms.get(d));
        }
        if (len == kBlock) {
            for (std::size_t i = 0; i < len; ++i) {
                std::int64_t d = docs[start + i];
                tmp[i] = static_cast<std::uint32_t>(d - prev - 1);
                prev = d;
                tmpf[i] = freqs[start + i] - 1;
            }
            int bd = bitpack::max_bits(tmp, kBlock);
            blocks_.put_u8(static_cast<std::uint8_t>(bd));
            bitpack::pack(tmp, bd, blocks_);
            int bf = bitpack::max_bits(tmpf, kBlock);
            blocks_.put_u8(static_cast<std::uint8_t>(bf));
            bitpack::pack(tmpf, bf, blocks_);
        } else {
            for (std::size_t i = 0; i < len; ++i) {
                std::int64_t d = docs[start + i];
                std::uint64_t delta = static_cast<std::uint64_t>(d - prev - 1);
                prev = d;
                std::uint32_t f = freqs[start + i];
                blocks_.put_varint((delta << 1) | (f == 1 ? 1u : 0u));
                if (f != 1) blocks_.put_varint(f);
            }
        }
        if (positions) {
            for (std::size_t i = 0; i < len; ++i) {
                std::uint32_t f = freqs[start + i];
                std::uint32_t last = 0;
                for (std::uint32_t k = 0; k < f; ++k) {
                    std::uint32_t p = positions[pos_index++];
                    posbuf_.put_varint(p - last);
                    last = p;
                }
            }
        }
        if (n >= kBlock) {
            std::int64_t last_doc = docs[start + len - 1];
            scratch_.put_varint(static_cast<std::uint64_t>(last_doc - prev_last));
            scratch_.put_varint(blocks_.size() - data_start);
            scratch_.put_varint(posbuf_.size() - prev_pos_size);
            scratch_.put_varint(max_tf);
            scratch_.put_varint(min_len);
            prev_last = last_doc;
            prev_pos_size = posbuf_.size();
        }
    }
    pst_.write(scratch_.data());
    pst_.write(blocks_.data());
    if (pos_ && positions) pos_->write(posbuf_.data());
    return meta;
}

PostingsIterator::PostingsIterator(const unsigned char* pst, std::size_t pst_size, const unsigned char* pos,
                                   std::size_t pos_size, const TermMeta& meta, bool has_positions,
                                   const NormsView& norms)
    : pst_(pst), pst_size_(pst_size), pos_(pos), pos_size_(pos_size), meta_(meta), has_positions_(has_positions) {
    if (meta.pst_offset > pst_size) throw CorruptionError("postings offset out of range");
    if (meta.df == 0) throw CorruptionError("term with zero df");
    std::size_t n = meta.df;
    if (n >= kBlock) {
        std::size_t nblocks = (n + kBlock - 1) / kBlock;
        full_blocks_ = n / kBlock;
        ByteReader r(pst + meta.pst_offset, pst_size - meta.pst_offset);
        skips_.resize(nblocks);
        std::int64_t prev_last = -1;
        std::uint64_t data = 0;
        std::uint64_t posoff = 0;
        term_min_len_ = ~0u;
        for (auto& s : skips_) {
            std::int64_t last = prev_last + static_cast<std::int64_t>(r.get_varint());
            if (last > static_cast<std::int64_t>(kNoMoreDocs) - 1) throw CorruptionError("skip doc overflow");
            s.last_doc = static_cast<DocId>(last);
            prev_last = last;
            s.data_off = data;
            data += r.get_varint();
            s.pos_off = posoff;
            posoff += r.get_varint();
            s.max_tf = r.get_varint32();
            s.min_len = r.get_varint32();
            term_max_tf_ = std::max(term_max_tf_, s.max_tf);
            term_min_len_ = std::min(term_min_len_, s.min_len);
        }
        blocks_start_ = meta.pst_offset + r.pos();
        if (blocks_start_ + data > pst_size) throw CorruptionError("postings blocks out of range");
    } else {
        full_blocks_ = 0;
        blocks_start_ = meta.pst_offset;
        skips_.resize(1);
        skips_[0].data_off = 0;
        skips_[0].pos_off = 0;
        load_block(0);
        std::uint32_t mt = 0;
        std::uint32_t ml = ~0u;
        for (std::size_t i = 0; i < count_; ++i) {
            mt = std::max(mt, freqs_[i]);
            ml = std::min(ml, norms.get(docs_[i]));
        }
        skips_[0].last_doc = docs_[count_ - 1];
        skips_[0].max_tf = mt;
        skips_[0].min_len = ml;
        term_max_tf_ = mt;
        term_min_len_ = ml;
    }
    idx_ = 0;
    count_ = 0;
}

void PostingsIterator::load_block(std::size_t b) {
    const SkipEntry& s = skips_[b];
    std::uint64_t off = blocks_start_ + s.data_off;
    if (off > pst_size_) throw CorruptionError("block offset out of range");
    ByteReader r(pst_ + off, pst_size_ - off);
    std::int64_t prev = b == 0 ? -1 : static_cast<std::int64_t>(skips_[b - 1].last_doc);
    if (b < full_blocks_) {
        int bd = r.get_u8();
        if (bd > 32) throw CorruptionError("bad bit width");
        std::size_t sz = bitpack::packed_size(bd);
        if (r.remaining() < sz) throw CorruptionError("truncated block");
        bitpack::unpack(r.cur(), bd, docs_);
        r.skip(sz);
        int bf = r.get_u8();
        if (bf > 32) throw CorruptionError("bad bit width");
        sz = bitpack::packed_size(bf);
        if (r.remaining() < sz) throw CorruptionError("truncated block");
        bitpack::unpack(r.cur(), bf, freqs_);
        for (std::size_t i = 0; i < kBlock; ++i) {
            prev += static_cast<std::int64_t>(docs_[i]) + 1;
            docs_[i] = static_cast<std::uint32_t>(prev);
            freqs_[i] += 1;
        }
        count_ = kBlock;
    } else {
        std::size_t len = meta_.df - full_blocks_ * kBlock;
        for (std::size_t i = 0; i < len; ++i) {
            std::uint64_t v = r.get_varint();
            prev += static_cast<std::int64_t>(v >> 1) + 1;
            if (prev >= static_cast<std::int64_t>(kNoMoreDocs)) throw CorruptionError("doc id overflow");
            docs_[i] = static_cast<std::uint32_t>(prev);
            freqs_[i] = (v & 1) ? 1 : r.get_varint32();
            if (freqs_[i] == 0) throw CorruptionError("zero frequency");
        }
        count_ = len;
    }
    block_ = b;
    idx_ = 0;
    if (has_positions_) {
        std::uint64_t p = meta_.pos_offset + s.pos_off;
        if (p > pos_size_) throw CorruptionError("positions offset out of range");
        pos_reader_ = ByteReader(pos_ + p, pos_size_ - p);
        pos_doc_ = 0;
        pos_cached_ = static_cast<std::size_t>(-1);
    }
}

DocId PostingsIterator::next() {
    if (!started_) {
        started_ = true;
        load_block(0);
        return doc_ = docs_[0];
    }
    if (doc_ == kNoMoreDocs) return doc_;
    if (idx_ + 1 < count_) {
        ++idx_;
        return doc_ = docs_[idx_];
    }
    if (block_ + 1 >= skips_.size()) return doc_ = kNoMoreDocs;
    load_block(block_ + 1);
    return doc_ = docs_[0];
}

DocId PostingsIterator::advance(DocId target) {
    if (started_ && (doc_ == kNoMoreDocs || doc_ >= target)) return doc_;
    std::size_t b = started_ ? block_ : 0;
    if (!started_ || skips_[b].last_doc < target) {
        // Find the first block whose last doc is >= target.
        auto it = std::lower_bound(skips_.begin() + static_cast<std::ptrdiff_t>(b), skips_.end(), target,
                                   [](const SkipEntry& s, DocId t) { return s.last_doc < t; });
        if (it == skips_.end()) {
            started_ = true;
            return doc_ = kNoMoreDocs;
        }
        std::size_t nb = static_cast<std::size_t>(it - skips_.begin());
        if (!started_ || nb != block_) load_block(nb);
        started_ = true;
    }
    // Linear scan inside the block (at most 128 entries).
    while (idx_ < count_ && docs_[idx_] < target) ++idx_;
    if (idx_ >= count_) throw CorruptionError("skip data does not match postings");
    return doc_ = docs_[idx_];
}

const std::vector<std::uint32_t>& PostingsIterator::positions() {
    if (!has_positions_) {
        positions_.assign(freq(), 0);
        return positions_;
    }
    if (pos_cached_ == idx_) return positions_;
    while (pos_doc_ < idx_) {
        for (std::uint32_t k = 0; k < freqs_[pos_doc_]; ++k) pos_reader_.get_varint();
        ++pos_doc_;
    }
    positions_.clear();
    std::uint32_t last = 0;
    for (std::uint32_t k = 0; k < freqs_[idx_]; ++k) {
        last += pos_reader_.get_varint32();
        positions_.push_back(last);
    }
    pos_doc_ = idx_ + 1;
    pos_cached_ = idx_;
    return positions_;
}

void PostingsIterator::shallow_advance(DocId target) {
    if (peek_ < skips_.size() && skips_[peek_].last_doc >= target) return;
    auto it = std::lower_bound(skips_.begin() + static_cast<std::ptrdiff_t>(peek_), skips_.end(), target,
                               [](const SkipEntry& s, DocId t) { return s.last_doc < t; });
    peek_ = static_cast<std::size_t>(it - skips_.begin());
}

DocId PostingsIterator::block_last_doc() const {
    return peek_ < skips_.size() ? skips_[peek_].last_doc : kNoMoreDocs;
}
std::uint32_t PostingsIterator::block_max_tf() const {
    return peek_ < skips_.size() ? skips_[peek_].max_tf : 0;
}
std::uint32_t PostingsIterator::block_min_len() const {
    return peek_ < skips_.size() ? skips_[peek_].min_len : ~0u;
}

}  // namespace tarn
