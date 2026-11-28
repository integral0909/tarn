#include "index/termdict.h"

#include <algorithm>

namespace tarn {

void TermDictWriter::begin_field(std::uint32_t field) {
    if (in_field_) throw Error("termdict: begin_field without end_field");
    if (!fields_.empty() && fields_.back().stats.field >= field) throw Error("termdict: fields out of order");
    fields_.push_back(FieldIndex{});
    fields_.back().stats.field = field;
    in_field_ = true;
    last_.clear();
}

void TermDictWriter::add(std::string_view term, const TermMeta& meta) {
    auto& f = fields_.back();
    if (f.stats.term_count > 0 && std::string_view(last_) >= term) throw Error("termdict: terms out of order");
    last_.assign(term);
    pending_.emplace_back(std::string(term), meta);
    ++f.stats.term_count;
    if (pending_.size() == kBlockTerms) flush_block();
}

void TermDictWriter::flush_block() {
    if (pending_.empty()) return;
    auto& f = fields_.back();
    BlockRef ref;
    ref.first = pending_.front().first;
    ref.offset = out_.offset();
    ref.count = static_cast<std::uint32_t>(pending_.size());
    ref.pst_base = pending_.front().second.pst_offset;
    ref.pos_base = pending_.front().second.pos_offset;
    ByteWriter w;
    std::string_view prev;
    std::uint64_t pst = ref.pst_base;
    std::uint64_t pos = ref.pos_base;
    for (auto& [term, m] : pending_) {
        std::size_t common = 0;
        while (common < prev.size() && common < term.size() && prev[common] == term[common]) ++common;
        w.put_varint(common);
        w.put_varint(term.size() - common);
        w.put_bytes(std::string_view(term).substr(common));
        w.put_varint(m.df);
        w.put_varint(m.ttf - m.df);
        w.put_varint(m.pst_offset - pst);
        w.put_varint(m.pos_offset - pos);
        pst = m.pst_offset;
        pos = m.pos_offset;
        prev = term;
    }
    out_.write(w.data());
    f.blocks.push_back(std::move(ref));
    pending_.clear();
}

void TermDictWriter::end_field(std::uint32_t doc_count, std::uint64_t sum_ttf) {
    flush_block();
    auto& f = fields_.back();
    f.stats.doc_count = doc_count;
    f.stats.sum_ttf = sum_ttf;
    in_field_ = false;
}

void TermDictWriter::finish() {
    if (in_field_) throw Error("termdict: finish inside field");
    std::uint64_t index_start = out_.offset();
    ByteWriter w;
    w.put_varint(fields_.size());
    for (auto& f : fields_) {
        w.put_varint(f.stats.field);
        w.put_varint(f.stats.doc_count);
        w.put_varint(f.stats.sum_ttf);
        w.put_varint(f.stats.term_count);
        w.put_varint(f.blocks.size());
        for (auto& b : f.blocks) {
            w.put_string(b.first);
            w.put_varint(b.offset);
            w.put_varint(b.count);
            w.put_varint(b.pst_base);
            w.put_varint(b.pos_base);
        }
    }
    w.put_u64(index_start);
    out_.write(w.data());
}

// ------------------------------------------------------------------ reader

TermDictReader::TermDictReader(std::string_view body) : body_(body) {
    if (body.size() < 8) throw CorruptionError("termdict too short");
    ByteReader tail(body.substr(body.size() - 8));
    std::uint64_t index_start = tail.get_u64();
    if (index_start < fs::kHeaderSize || index_start - fs::kHeaderSize > body.size() - 8)
        throw CorruptionError("termdict index offset out of range");
    // Offsets in the file are absolute; the body starts after the header.
    std::size_t rel = static_cast<std::size_t>(index_start - fs::kHeaderSize);
    ByteReader r(body.substr(rel, body.size() - 8 - rel));
    std::uint64_t nf = r.get_varint();
    if (nf > 65536) throw CorruptionError("termdict: too many fields");
    std::uint32_t last_field = 0;
    for (std::uint64_t i = 0; i < nf; ++i) {
        FieldIndex f;
        f.stats.field = r.get_varint32();
        if (i > 0 && f.stats.field <= last_field) throw CorruptionError("termdict: fields out of order");
        last_field = f.stats.field;
        f.stats.doc_count = r.get_varint32();
        f.stats.sum_ttf = r.get_varint();
        f.stats.term_count = r.get_varint();
        std::uint64_t nb = r.get_varint();
        if (nb > r.remaining()) throw CorruptionError("termdict: bad block count");
        f.blocks.reserve(nb);
        for (std::uint64_t b = 0; b < nb; ++b) {
            BlockRef ref;
            ref.first = std::string(r.get_string());
            ref.offset = r.get_varint();
            ref.count = r.get_varint32();
            ref.pst_base = r.get_varint();
            ref.pos_base = r.get_varint();
            if (ref.offset < fs::kHeaderSize || ref.offset >= index_start || ref.count == 0 ||
                ref.count > TermDictWriter::kBlockTerms)
                throw CorruptionError("termdict: bad block reference");
            f.blocks.push_back(std::move(ref));
        }
        fields_.push_back(std::move(f));
    }
}

const TermDictReader::FieldIndex* TermDictReader::find_field(std::uint32_t field) const {
    auto it = std::lower_bound(fields_.begin(), fields_.end(), field,
                               [](const FieldIndex& f, std::uint32_t v) { return f.stats.field < v; });
    if (it == fields_.end() || it->stats.field != field) return nullptr;
    return &*it;
}

const FieldStats* TermDictReader::stats(std::uint32_t field) const {
    const FieldIndex* f = find_field(field);
    return f ? &f->stats : nullptr;
}

std::vector<FieldStats> TermDictReader::all_stats() const {
    std::vector<FieldStats> out;
    for (auto& f : fields_) out.push_back(f.stats);
    return out;
}

void TermDictReader::decode_block(const FieldIndex& f, std::size_t b, std::vector<std::string>& terms,
                                  std::vector<TermMeta>& metas) const {
    const BlockRef& ref = f.blocks[b];
    std::size_t rel = static_cast<std::size_t>(ref.offset - fs::kHeaderSize);
    ByteReader r(body_.substr(rel));
    terms.clear();
    metas.clear();
    std::string prev;
    std::uint64_t pst = ref.pst_base;
    std::uint64_t pos = ref.pos_base;
    for (std::uint32_t i = 0; i < ref.count; ++i) {
        std::uint64_t common = r.get_varint();
        std::uint64_t suffix = r.get_varint();
        if (common > prev.size()) throw CorruptionError("termdict: bad prefix length");
        std::string t = prev.substr(0, static_cast<std::size_t>(common));
        t.append(r.get_bytes(static_cast<std::size_t>(suffix)));
        TermMeta m;
        m.df = r.get_varint32();
        m.ttf = r.get_varint() + m.df;
        pst += r.get_varint();
        pos += r.get_varint();
        m.pst_offset = pst;
        m.pos_offset = pos;
        prev = t;
        terms.push_back(std::move(t));
        metas.push_back(m);
    }
}

std::optional<TermMeta> TermDictReader::lookup(std::uint32_t field, std::string_view term) const {
    const FieldIndex* f = find_field(field);
    if (!f || f->blocks.empty()) return std::nullopt;
    // Last block whose first term <= term.
    auto it = std::upper_bound(f->blocks.begin(), f->blocks.end(), term,
                               [](std::string_view t, const BlockRef& b) { return t < std::string_view(b.first); });
    if (it == f->blocks.begin()) return std::nullopt;
    std::size_t b = static_cast<std::size_t>(it - f->blocks.begin()) - 1;
    std::vector<std::string> terms;
    std::vector<TermMeta> metas;
    decode_block(*f, b, terms, metas);
    auto t = std::lower_bound(terms.begin(), terms.end(), term,
                              [](const std::string& a, std::string_view v) { return std::string_view(a) < v; });
    if (t == terms.end() || *t != term) return std::nullopt;
    return metas[static_cast<std::size_t>(t - terms.begin())];
}

std::unique_ptr<TermsEnum> TermDictReader::terms(std::uint32_t field) const {
    for (std::size_t i = 0; i < fields_.size(); ++i)
        if (fields_[i].stats.field == field) return std::make_unique<TermsEnum>(*this, i);
    return nullptr;
}

void TermDictReader::verify() const {
    std::vector<std::string> terms;
    std::vector<TermMeta> metas;
    for (auto& f : fields_) {
        std::string last;
        std::uint64_t count = 0;
        for (std::size_t b = 0; b < f.blocks.size(); ++b) {
            decode_block(f, b, terms, metas);
            if (terms.front() != f.blocks[b].first) throw CorruptionError("termdict: block index mismatch");
            for (auto& t : terms) {
                if (count > 0 && t <= last) throw CorruptionError("termdict: terms out of order");
                last = t;
                ++count;
            }
        }
        if (count != f.stats.term_count) throw CorruptionError("termdict: term count mismatch");
    }
}

TermsEnum::TermsEnum(const TermDictReader& r, std::size_t field_index) : r_(r), field_(field_index) {}

void TermsEnum::load(std::size_t block) {
    if (block == block_) return;
    r_.decode_block(r_.fields_[field_], block, terms_, metas_);
    block_ = block;
}

bool TermsEnum::first() {
    const auto& f = r_.fields_[field_];
    if (f.blocks.empty()) return valid_ = false;
    load(0);
    pos_ = 0;
    return valid_ = true;
}

bool TermsEnum::next() {
    if (!valid_) return false;
    if (pos_ + 1 < terms_.size()) {
        ++pos_;
        return true;
    }
    const auto& f = r_.fields_[field_];
    if (block_ + 1 >= f.blocks.size()) return valid_ = false;
    load(block_ + 1);
    pos_ = 0;
    return true;
}

bool TermsEnum::seek_ceil(std::string_view target) {
    const auto& f = r_.fields_[field_];
    if (f.blocks.empty()) return valid_ = false;
    auto it = std::upper_bound(f.blocks.begin(), f.blocks.end(), target,
                               [](std::string_view t, const auto& b) { return t < std::string_view(b.first); });
    std::size_t b = it == f.blocks.begin() ? 0 : static_cast<std::size_t>(it - f.blocks.begin()) - 1;
    load(b);
    auto t = std::lower_bound(terms_.begin(), terms_.end(), target,
                              [](const std::string& a, std::string_view v) { return std::string_view(a) < v; });
    if (t != terms_.end()) {
        pos_ = static_cast<std::size_t>(t - terms_.begin());
        return valid_ = true;
    }
    if (b + 1 >= f.blocks.size()) return valid_ = false;
    load(b + 1);
    pos_ = 0;
    return valid_ = true;
}

}  // namespace tarn
