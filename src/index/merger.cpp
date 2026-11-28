#include "index/merger.h"

#include <algorithm>
#include <cstdint>
#include <queue>
#include <set>

namespace tarn {

MergeResult merge_segments(const std::string& dir, const std::string& name, const std::vector<MergeSource>& sources,
                           const Schema& schema, bool sync) {
    MergeResult res;
    std::uint32_t total = 0;
    res.docmap.resize(sources.size());
    for (std::size_t s = 0; s < sources.size(); ++s) {
        const auto& src = sources[s];
        std::uint32_t n = src.core->doc_count();
        res.docmap[s].assign(n, -1);
        for (DocId d = 0; d < n; ++d) {
            if (src.deletes && src.deletes->test(d)) continue;
            res.docmap[s][d] = total++;
        }
    }

    SegmentWriter w(dir, name, total);

    // Every field that has terms in any source.
    std::set<std::uint32_t> fields;
    for (const auto& src : sources)
        for (const auto& st : src.core->all_field_stats()) fields.insert(st.field);

    // Norms for text fields.
    for (std::uint32_t f : fields) {
        bool positions = false;
        for (const auto& src : sources)
            if (src.core->has_positions(f)) positions = true;
        if (!positions) continue;
        std::vector<std::uint32_t> lens(total, 0);
        for (std::size_t s = 0; s < sources.size(); ++s) {
            NormsView nv = sources[s].core->norms(f);
            if (!nv.base) continue;
            for (DocId d = 0; d < sources[s].core->doc_count(); ++d) {
                std::int64_t nd = res.docmap[s][d];
                if (nd >= 0) lens[static_cast<std::size_t>(nd)] = nv.get(d);
            }
        }
        w.set_norms(f, std::move(lens));
    }

    std::vector<DocId> docs;
    std::vector<std::uint32_t> freqs;
    std::vector<std::uint32_t> positions;
    for (std::uint32_t f : fields) {
        bool has_pos = false;
        for (const auto& src : sources)
            if (src.core->has_positions(f)) has_pos = true;
        w.begin_field(f, has_pos);

        // K-way merge of the sources' term enumerations.
        std::vector<std::unique_ptr<TermsEnum>> enums(sources.size());
        using Item = std::pair<std::string, std::size_t>;
        auto cmp = [](const Item& a, const Item& b) {
            return a.first != b.first ? a.first > b.first : a.second > b.second;
        };
        std::priority_queue<Item, std::vector<Item>, decltype(cmp)> heap(cmp);
        for (std::size_t s = 0; s < sources.size(); ++s) {
            enums[s] = sources[s].core->terms(f);
            if (enums[s] && enums[s]->first()) heap.push({enums[s]->term(), s});
        }
        Bitmap seen(total);
        std::uint64_t sum_ttf = 0;
        while (!heap.empty()) {
            std::string term = heap.top().first;
            std::vector<std::size_t> holders;
            while (!heap.empty() && heap.top().first == term) {
                holders.push_back(heap.top().second);
                heap.pop();
            }
            std::sort(holders.begin(), holders.end());
            docs.clear();
            freqs.clear();
            positions.clear();
            for (std::size_t s : holders) {
                auto it = sources[s].core->postings(f, enums[s]->meta(), has_pos);
                for (DocId d = it->next(); d != kNoMoreDocs; d = it->next()) {
                    std::int64_t nd = res.docmap[s][d];
                    if (nd < 0) continue;
                    docs.push_back(static_cast<DocId>(nd));
                    freqs.push_back(it->freq());
                    if (has_pos) {
                        const auto& ps = it->positions();
                        positions.insert(positions.end(), ps.begin(), ps.end());
                    }
                }
                if (enums[s]->next()) heap.push({enums[s]->term(), s});
            }
            if (docs.empty()) continue;
            for (std::size_t i = 0; i < docs.size(); ++i) {
                seen.set(docs[i]);
                sum_ttf += freqs[i];
            }
            w.add_term(term, docs.data(), freqs.data(), docs.size(), has_pos ? positions.data() : nullptr);
        }
        w.end_field(seen.count(), sum_ttf);
    }

    // Stored documents.
    for (std::size_t s = 0; s < sources.size(); ++s)
        for (DocId d = 0; d < sources[s].core->doc_count(); ++d)
            if (res.docmap[s][d] >= 0) w.add_stored(sources[s].core->stored(d));

    // Doc values.
    std::vector<DocValuesColumn> cols;
    for (const auto& def : schema.fields()) {
        if (def.type != FieldType::Keyword && def.type != FieldType::Numeric) continue;
        DocValuesColumn col;
        col.field = def.id;
        bool any = false;
        if (def.type == FieldType::Keyword) {
            col.type = DocValuesType::Keyword;
            col.keywords.resize(total);
            for (std::size_t s = 0; s < sources.size(); ++s) {
                const KeywordValues* kv = sources[s].core->keyword_values(def.id);
                if (!kv) continue;
                any = true;
                for (DocId d = 0; d < sources[s].core->doc_count(); ++d) {
                    std::int64_t nd = res.docmap[s][d];
                    if (nd < 0) continue;
                    std::int64_t o = kv->ord(d);
                    if (o >= 0)
                        col.keywords[static_cast<std::size_t>(nd)] =
                            std::string(kv->value(static_cast<std::uint32_t>(o)));
                }
            }
        } else {
            col.type = DocValuesType::Numeric;
            col.numbers.resize(total);
            for (std::size_t s = 0; s < sources.size(); ++s) {
                const NumericValues* nv = sources[s].core->numeric_values(def.id);
                if (!nv) continue;
                any = true;
                for (DocId d = 0; d < sources[s].core->doc_count(); ++d) {
                    std::int64_t nd = res.docmap[s][d];
                    if (nd >= 0 && nv->has(d)) col.numbers[static_cast<std::size_t>(nd)] = nv->get(d);
                }
            }
        }
        if (any) cols.push_back(std::move(col));
    }
    w.set_doc_values(std::move(cols));
    res.info = w.finish(sync);
    return res;
}

}  // namespace tarn
