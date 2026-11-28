#include "index/segment.h"

#include <algorithm>
#include <cstdio>
#include <unordered_map>

#include "util/bytes.h"

namespace tarn {

const char* const kSegmentExtensions[6] = {"tim", "pst", "pos", "nrm", "sto", "dvs"};

std::string segment_file(const std::string& name, const char* ext) {
    return name + "." + ext;
}

std::string deletes_file(const std::string& name, std::uint64_t gen) {
    return name + "_" + std::to_string(gen) + ".del";
}

// ------------------------------------------------------------ SegmentWriter

SegmentWriter::SegmentWriter(std::string dir, std::string name, std::uint32_t doc_count)
    : dir_(std::move(dir)), name_(std::move(name)), doc_count_(doc_count) {
    tim_ = std::make_unique<fs::FileWriter>(fs::join(dir_, segment_file(name_, "tim")), "TIM");
    pst_ = std::make_unique<fs::FileWriter>(fs::join(dir_, segment_file(name_, "pst")), "PST");
    pos_ = std::make_unique<fs::FileWriter>(fs::join(dir_, segment_file(name_, "pos")), "POS");
    sto_ = std::make_unique<fs::FileWriter>(fs::join(dir_, segment_file(name_, "sto")), "STO");
    dict_ = std::make_unique<TermDictWriter>(*tim_);
    postings_ = std::make_unique<PostingsWriter>(*pst_, pos_.get());
    stored_ = std::make_unique<StoredWriter>(*sto_);
}

SegmentWriter::~SegmentWriter() {
    if (!finished_) {
        try {
            abort();
        } catch (...) {
        }
    }
}

void SegmentWriter::abort() {
    tim_.reset();
    pst_.reset();
    pos_.reset();
    sto_.reset();
    finished_ = true;
    for (const char* ext : kSegmentExtensions) {
        std::string p = fs::join(dir_, segment_file(name_, ext));
        if (fs::exists(p)) {
            // Plain unlink: a crash simulation must not be able to stop the
            // cleanup of files that no commit refers to.
            std::remove(p.c_str());
        }
    }
}

void SegmentWriter::set_norms(std::uint32_t field, std::vector<std::uint32_t> lengths) {
    lengths.resize(doc_count_, 0);
    norms_[field] = std::move(lengths);
}

void SegmentWriter::begin_field(std::uint32_t field, bool has_positions) {
    dict_->begin_field(field);
    has_positions_ = has_positions;
    current_norms_ = NormsView{};
    auto it = norms_.find(field);
    if (it != norms_.end()) {
        std::uint32_t maxv = 0;
        for (auto l : it->second) maxv = std::max(maxv, l);
        int bits = packed::width_for(maxv);
        norm_scratch_.assign(it->second.begin(), it->second.end());
        norm_bytes_.clear();
        packed::write(norm_scratch_, bits, norm_bytes_);
        current_norms_ = NormsView{reinterpret_cast<const unsigned char*>(norm_bytes_.data().data()), bits, doc_count_};
    }
}

void SegmentWriter::add_term(std::string_view term, const DocId* docs, const std::uint32_t* freqs, std::size_t n,
                             const std::uint32_t* positions) {
    TermMeta m = postings_->add(docs, freqs, n, has_positions_ ? positions : nullptr, current_norms_);
    dict_->add(term, m);
}

void SegmentWriter::end_field(std::uint32_t doc_count, std::uint64_t sum_ttf) {
    dict_->end_field(doc_count, sum_ttf);
}

void SegmentWriter::add_stored(std::string_view source) {
    stored_->add(source);
}

void SegmentWriter::set_doc_values(std::vector<DocValuesColumn> cols) {
    dv_ = std::move(cols);
}

SegmentInfo SegmentWriter::finish(bool sync) {
    if (stored_->count() != doc_count_) throw Error("segment writer: stored count does not match doc count");
    dict_->finish();
    stored_->finish();
    tim_->finish(sync);
    pst_->finish(sync);
    pos_->finish(sync);
    sto_->finish(sync);
    {
        // Norms: per field id, flag (has positions), width, packed lengths.
        fs::FileWriter nrm(fs::join(dir_, segment_file(name_, "nrm")), "NRM");
        ByteWriter w;
        w.put_u32(doc_count_);
        w.put_u32(static_cast<std::uint32_t>(norms_.size()));
        for (auto& [field, lens] : norms_) {
            std::uint32_t maxv = 0;
            for (auto l : lens) maxv = std::max(maxv, l);
            int bits = packed::width_for(maxv);
            w.put_u32(field);
            w.put_u32(static_cast<std::uint32_t>(bits));
            std::vector<std::uint64_t> v(lens.begin(), lens.end());
            packed::write(v, bits, w);
        }
        nrm.write(w.data());
        nrm.finish(sync);
    }
    {
        fs::FileWriter dvs(fs::join(dir_, segment_file(name_, "dvs")), "DVS");
        write_doc_values(dvs, doc_count_, dv_);
        dvs.finish(sync);
    }
    finished_ = true;
    SegmentInfo info;
    info.name = name_;
    info.doc_count = doc_count_;
    for (const char* ext : kSegmentExtensions)
        info.size_bytes += fs::file_size(fs::join(dir_, segment_file(name_, ext)));
    return info;
}

// -------------------------------------------------------------- SegmentCore

SegmentCore::SegmentCore(std::string dir, std::string name, std::uint32_t doc_count, bool verify_crc)
    : dir_(std::move(dir)), name_(std::move(name)), doc_count_(doc_count) {
    auto open = [&](const char* ext, const char* kind) {
        auto f = std::make_unique<fs::IndexFile>(fs::join(dir_, segment_file(name_, ext)), kind, verify_crc);
        size_bytes_ += f->file_size();
        return f;
    };
    tim_ = open("tim", "TIM");
    pst_ = open("pst", "PST");
    pos_ = open("pos", "POS");
    nrm_ = open("nrm", "NRM");
    sto_ = open("sto", "STO");
    dvs_ = open("dvs", "DVS");
    dict_ = std::make_unique<TermDictReader>(tim_->body());
    stored_ = std::make_unique<StoredReader>(sto_->body_ptr() - fs::kHeaderSize, sto_->file_size() - fs::kFooterSize);
    if (stored_->count() != doc_count_) throw CorruptionError(name_ + ": stored doc count mismatch");
    dv_ = std::make_unique<DocValuesReader>(dvs_->body_ptr() - fs::kHeaderSize, dvs_->file_size() - fs::kFooterSize);
    if (dv_->doc_count() != doc_count_) throw CorruptionError(name_ + ": doc values count mismatch");
    ByteReader r(nrm_->body());
    if (r.get_u32() != doc_count_) throw CorruptionError(name_ + ": norms doc count mismatch");
    std::uint32_t nf = r.get_u32();
    for (std::uint32_t i = 0; i < nf; ++i) {
        std::uint32_t field = r.get_u32();
        int bits = static_cast<int>(r.get_u32());
        if (bits > 32) throw CorruptionError(name_ + ": bad norms width");
        std::size_t bytes = packed::bytes_for(doc_count_, bits);
        NormInfo ni;
        ni.view = NormsView{r.cur(), bits, doc_count_};
        ni.positions = true;
        r.skip(bytes);
        norms_[field] = ni;
    }
}

SegmentCore::~SegmentCore() {
    if (!obsolete_) return;
    tim_.reset();
    pst_.reset();
    pos_.reset();
    nrm_.reset();
    sto_.reset();
    dvs_.reset();
    for (const char* ext : kSegmentExtensions) std::remove(fs::join(dir_, segment_file(name_, ext)).c_str());
}

bool SegmentCore::has_positions(std::uint32_t field) const {
    return norms_.count(field) > 0;
}

NormsView SegmentCore::norms(std::uint32_t field) const {
    auto it = norms_.find(field);
    return it == norms_.end() ? NormsView{} : it->second.view;
}

std::unique_ptr<PostingsIterator> SegmentCore::postings(std::uint32_t field, const TermMeta& meta,
                                                        bool positions) const {
    bool pos = positions && has_positions(field);
    return std::make_unique<PostingsIterator>(pst_->body_ptr() - fs::kHeaderSize, pst_->file_size() - fs::kFooterSize,
                                              pos_->body_ptr() - fs::kHeaderSize, pos_->file_size() - fs::kFooterSize,
                                              meta, pos, norms(field));
}

std::unique_ptr<PostingsIterator> SegmentCore::postings(std::uint32_t field, std::string_view text,
                                                        bool positions) const {
    auto m = dict_->lookup(field, text);
    if (!m) return nullptr;
    return postings(field, *m, positions);
}

void SegmentCore::verify() const {
    tim_->verify();
    pst_->verify();
    pos_->verify();
    nrm_->verify();
    sto_->verify();
    dvs_->verify();
    dict_->verify();
    stored_->verify();
    dv_->verify();
    // Walk every postings list: doc ids must be in range and increasing.
    for (const auto& st : dict_->all_stats()) {
        auto e = dict_->terms(st.field);
        if (!e) continue;
        std::uint64_t ttf_sum = 0;
        for (bool v = e->first(); v; v = e->next()) {
            auto it = postings(st.field, e->meta(), true);
            std::uint32_t n = 0;
            std::uint64_t ttf = 0;
            DocId last = 0;
            for (DocId d = it->next(); d != kNoMoreDocs; d = it->next()) {
                if (d >= doc_count_) throw CorruptionError(name_ + ": doc id out of range in postings");
                if (n > 0 && d <= last) throw CorruptionError(name_ + ": postings not increasing");
                last = d;
                ttf += it->freq();
                if (has_positions(st.field)) {
                    const auto& ps = it->positions();
                    for (std::size_t k = 1; k < ps.size(); ++k)
                        if (ps[k] < ps[k - 1]) throw CorruptionError(name_ + ": positions not sorted");
                }
                ++n;
            }
            if (n != e->meta().df) throw CorruptionError(name_ + ": df mismatch for term");
            if (ttf != e->meta().ttf) throw CorruptionError(name_ + ": ttf mismatch for term");
            ttf_sum += ttf;
        }
        if (ttf_sum != st.sum_ttf) throw CorruptionError(name_ + ": field token count mismatch");
    }
}

// ------------------------------------------------------------------ deletes

void write_deletes(const std::string& dir, const std::string& name, std::uint64_t gen, const Bitmap& bits, bool sync) {
    fs::FileWriter w(fs::join(dir, deletes_file(name, gen)), "DEL");
    ByteWriter b;
    bits.serialize(b);
    w.write(b.data());
    w.finish(sync);
}

Bitmap read_deletes(const std::string& dir, const std::string& name, std::uint64_t gen, std::uint32_t doc_count) {
    fs::IndexFile f(fs::join(dir, deletes_file(name, gen)), "DEL", true);
    ByteReader r(f.body());
    Bitmap b = Bitmap::deserialize(r);
    if (b.size() != doc_count) throw CorruptionError(name + ": deletes size mismatch");
    return b;
}

// --------------------------------------------------------------- MemSegment

DocId MemSegment::add(const AnalyzedDoc& doc) {
    DocId d = doc_count();
    auto prev = ids_.find(doc.id);
    if (prev != ids_.end()) {
        if (!deleted_.bits[prev->second]) {
            deleted_.bits[prev->second] = true;
            ++deleted_.n;
        }
        prev->second = d;
    } else {
        ids_.emplace(doc.id, d);
    }
    deleted_.bits.push_back(false);
    sources_.push_back(doc.source);
    ram_ += doc.source.size() + doc.id.size() + 64;

    for (const auto& af : doc.fields) {
        const FieldDef* def = schema_->field(af.field);
        if (!def) continue;
        if (def->type == FieldType::Text || def->type == FieldType::Keyword) {
            if (!af.tokens.empty()) {
                FieldBuf& fb = fields_[af.field];
                fb.lengths.resize(d + 1, 0);
                fb.lengths[d] = static_cast<std::uint32_t>(af.tokens.size());
                fb.doc_count++;
                fb.sum_ttf += af.tokens.size();
                // Group positions per term for this doc.
                std::unordered_map<std::string_view, std::vector<std::uint32_t>> per_term;
                for (const auto& t : af.tokens) per_term[t.text].push_back(t.position);
                for (auto& [text, positions] : per_term) {
                    auto it = fb.terms.find(std::string(text));
                    if (it == fb.terms.end()) {
                        it = fb.terms.emplace(std::string(text), TermBuf{}).first;
                        ram_ += text.size() + 96;
                    }
                    TermBuf& tb = it->second;
                    tb.docs.push_back(d);
                    tb.freqs.push_back(static_cast<std::uint32_t>(positions.size()));
                    std::sort(positions.begin(), positions.end());
                    if (def->type == FieldType::Text)
                        tb.positions.insert(tb.positions.end(), positions.begin(), positions.end());
                    ram_ += 8 + positions.size() * 4;
                }
            }
        }
        if (af.keyword_dv && def->type == FieldType::Keyword) {
            auto& col = dv_[af.field];
            col.field = af.field;
            col.type = DocValuesType::Keyword;
            col.keywords.resize(d + 1);
            col.keywords[d] = *af.keyword_dv;
            ram_ += af.keyword_dv->size() + 32;
        }
        if (af.numeric_dv && def->type == FieldType::Numeric) {
            auto& col = dv_[af.field];
            col.field = af.field;
            col.type = DocValuesType::Numeric;
            col.numbers.resize(d + 1);
            col.numbers[d] = *af.numeric_dv;
            ram_ += 16;
        }
    }
    return d;
}

bool MemSegment::remove(std::string_view id) {
    auto it = ids_.find(std::string(id));
    if (it == ids_.end()) return false;
    if (deleted_.bits[it->second]) return false;
    deleted_.bits[it->second] = true;
    ++deleted_.n;
    return true;
}

SegmentInfo MemSegment::flush(const std::string& dir, const std::string& name, bool sync, Bitmap& deletes) const {
    std::uint32_t n = doc_count();
    SegmentWriter w(dir, name, n);
    for (const auto& [field, fb] : fields_) {
        const FieldDef* def = schema_->field(field);
        if (def && def->type == FieldType::Text) w.set_norms(field, fb.lengths);
    }
    for (const auto& [field, fb] : fields_) {
        const FieldDef* def = schema_->field(field);
        bool positions = def && def->type == FieldType::Text;
        std::vector<const std::pair<const std::string, TermBuf>*> sorted;
        sorted.reserve(fb.terms.size());
        for (const auto& kv : fb.terms) sorted.push_back(&kv);
        std::sort(sorted.begin(), sorted.end(), [](auto* a, auto* b) { return a->first < b->first; });
        w.begin_field(field, positions);
        for (auto* kv : sorted) {
            const TermBuf& tb = kv->second;
            w.add_term(kv->first, tb.docs.data(), tb.freqs.data(), tb.docs.size(),
                       positions ? tb.positions.data() : nullptr);
        }
        w.end_field(fb.doc_count, fb.sum_ttf);
    }
    for (const auto& s : sources_) w.add_stored(s);
    std::vector<DocValuesColumn> cols;
    for (const auto& [field, col] : dv_) {
        DocValuesColumn c = col;
        if (c.type == DocValuesType::Keyword)
            c.keywords.resize(n);
        else
            c.numbers.resize(n);
        cols.push_back(std::move(c));
    }
    w.set_doc_values(std::move(cols));
    SegmentInfo info = w.finish(sync);
    deletes = Bitmap(n);
    for (std::uint32_t d = 0; d < n; ++d)
        if (deleted_.bits[d]) deletes.set(d);
    info.del_count = deletes.count();
    return info;
}

}  // namespace tarn
