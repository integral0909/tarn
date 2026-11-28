#include "search/searcher.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <set>
#include <unordered_map>

#include "search/levenshtein.h"
#include "search/query_parser.h"
#include "util/utf8.h"

namespace tarn {

Searcher::Searcher(std::shared_ptr<const Snapshot> snapshot, Bm25 bm25) : snap_(std::move(snapshot)), bm25_(bm25) {}

QueryPtr Searcher::parse(std::string_view text) const {
    return QueryParser(snap_->schema()).parse(text);
}

// -------------------------------------------------------------- statistics

std::uint64_t Searcher::field_doc_count(std::uint32_t field) {
    auto it = field_stats_.find(field);
    if (it == field_stats_.end()) {
        std::uint64_t dc = 0, ttf = 0;
        for (const auto& seg : snap_->segments()) {
            if (const FieldStats* fs = seg.core->field_stats(field)) {
                dc += fs->doc_count;
                ttf += fs->sum_ttf;
            }
        }
        it = field_stats_.emplace(field, std::make_pair(dc, ttf)).first;
    }
    return it->second.first;
}

double Searcher::avg_field_length(std::uint32_t field) {
    std::uint64_t dc = field_doc_count(field);
    if (dc == 0) return 1.0;
    return static_cast<double>(field_stats_[field].second) / static_cast<double>(dc);
}

std::uint64_t Searcher::doc_freq(std::uint32_t field, const std::string& term) {
    auto key = std::make_pair(field, term);
    auto it = df_.find(key);
    if (it != df_.end()) return it->second;
    std::uint64_t df = 0;
    for (const auto& seg : snap_->segments())
        if (auto m = seg.core->term(field, term)) df += m->df;
    df_.emplace(key, df);
    return df;
}

double Searcher::term_weight(std::uint32_t field, const std::string& term, double boost) {
    double n = static_cast<double>(field_doc_count(field));
    double df = static_cast<double>(doc_freq(field, term));
    return boost * Bm25::idf(n, df);
}

// ----------------------------------------------------------------- rewrite

namespace {

// Smallest string greater than every string that starts with prefix, or
// empty if there is none.
std::string prefix_successor(std::string prefix) {
    while (!prefix.empty() && static_cast<unsigned char>(prefix.back()) == 0xFF) prefix.pop_back();
    if (!prefix.empty()) prefix.back() = static_cast<char>(static_cast<unsigned char>(prefix.back()) + 1);
    return prefix;
}

}  // namespace

QueryPtr Searcher::rewrite(const QueryPtr& q) {
    if (q->kind == Query::Kind::Bool) {
        auto copy = std::make_shared<Query>(*q);
        for (auto& c : copy->clauses) c.query = rewrite(c.query);
        return copy;
    }
    if (q->kind != Query::Kind::Fuzzy) return q;

    // Collect matching terms from every segment with the automaton,
    // skipping whole subtrees of the term dictionary once it is dead.
    std::map<std::string, int> found;  // term -> distance
    LevenshteinAutomaton la(q->term, q->max_edits);
    for (const auto& seg : snap_->segments()) {
        auto e = seg.core->terms(q->field);
        if (!e || !e->first()) continue;
        std::vector<std::pair<std::size_t, int>> chain;  // (byte end, state) per code point
        std::string prev;
        while (e->valid()) {
            const std::string term = e->term();
            std::size_t common = 0;
            while (common < prev.size() && common < term.size() && prev[common] == term[common]) ++common;
            while (!chain.empty() && chain.back().first > common) chain.pop_back();
            std::size_t pos = chain.empty() ? 0 : chain.back().first;
            int state = chain.empty() ? la.start() : chain.back().second;
            bool dead = false;
            while (pos < term.size()) {
                std::size_t start = pos;
                char32_t c = utf8::decode(term, pos);
                (void)start;
                state = la.step(state, c);
                if (state == LevenshteinAutomaton::kDead) {
                    dead = true;
                    break;
                }
                chain.emplace_back(pos, state);
            }
            prev = term;
            if (dead) {
                std::string next = prefix_successor(term.substr(0, pos));
                if (next.empty() || !e->seek_ceil(next)) break;
                continue;
            }
            int dist = la.accepts(state);
            if (dist >= 0) {
                auto it = found.find(term);
                if (it == found.end() || dist < it->second) found[term] = dist;
            }
            if (!e->next()) break;
        }
    }
    struct Cand {
        std::string term;
        int dist;
        std::uint64_t df;
    };
    std::vector<Cand> cands;
    for (const auto& [t, d] : found) cands.push_back({t, d, doc_freq(q->field, t)});
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        if (a.dist != b.dist) return a.dist < b.dist;
        if (a.df != b.df) return a.df > b.df;
        return a.term < b.term;
    });
    if (cands.size() > kMaxFuzzyExpansions) cands.resize(kMaxFuzzyExpansions);
    if (cands.empty()) return Query::make_none();
    std::vector<Clause> cs;
    for (const auto& c : cands) {
        auto t = Query::make_term(q->field, c.term);
        cs.push_back(Clause{Occur::Should, t});
    }
    auto b = Query::make_bool(std::move(cs));
    b->boost = q->boost;
    return b;
}

// ------------------------------------------------------------------- build

ScorerPtr Searcher::build(const Query& q, const Snapshot::Segment& seg, double boost) {
    boost *= q.boost;
    const SegmentCore& core = *seg.core;
    switch (q.kind) {
        case Query::Kind::None:
            return nullptr;
        case Query::Kind::All:
            return std::make_unique<AllScorer>(core.doc_count(), boost);
        case Query::Kind::Term: {
            auto m = core.term(q.field, q.term);
            if (!m) return nullptr;
            return std::make_unique<TermScorer>(core.postings(q.field, *m, false), term_weight(q.field, q.term, boost),
                                                avg_field_length(q.field), core.norms(q.field), bm25_);
        }
        case Query::Kind::Phrase: {
            std::vector<std::unique_ptr<PostingsIterator>> its;
            double weight = 0;
            for (const auto& t : q.terms) {
                auto m = core.term(q.field, t);
                if (!m) return nullptr;
                its.push_back(core.postings(q.field, *m, true));
                weight += term_weight(q.field, t, boost);
            }
            if (its.empty()) return nullptr;
            return std::make_unique<PhraseScorer>(std::move(its), q.positions, q.slop, weight,
                                                  avg_field_length(q.field), core.norms(q.field), bm25_);
        }
        case Query::Kind::Prefix: {
            auto e = core.terms(q.field);
            if (!e) return nullptr;
            Bitmap bits(core.doc_count());
            if (q.term.empty() ? e->first() : e->seek_ceil(q.term)) {
                do {
                    const std::string& t = e->term();
                    if (t.compare(0, q.term.size(), q.term) != 0) break;
                    auto it = core.postings(q.field, e->meta(), false);
                    for (DocId d = it->next(); d != kNoMoreDocs; d = it->next()) bits.set(d);
                } while (e->next());
            }
            if (!bits.any()) return nullptr;
            return std::make_unique<BitsetScorer>(std::move(bits), boost);
        }
        case Query::Kind::Fuzzy: {
            // Normally rewritten up front; rewrite now for direct callers.
            auto r = rewrite(std::make_shared<Query>(q));
            auto copy = std::make_shared<Query>(*r);
            copy->boost = r->boost / (q.boost == 0 ? 1 : q.boost);
            return build(*copy, seg, boost);
        }
        case Query::Kind::Range: {
            if (q.numeric) {
                const NumericValues* nv = core.numeric_values(q.field);
                if (!nv) return nullptr;
                double lo = q.lo ? *q.lo : -std::numeric_limits<double>::infinity();
                double hi = q.hi ? *q.hi : std::numeric_limits<double>::infinity();
                return std::make_unique<RangeScorer>(core.doc_count(), nv, lo, hi, q.lo ? q.lo_inclusive : true,
                                                     q.hi ? q.hi_inclusive : true, boost);
            }
            const KeywordValues* kv = core.keyword_values(q.field);
            if (!kv || kv->value_count() == 0) return nullptr;
            std::int64_t lo = 0;
            std::int64_t hi = static_cast<std::int64_t>(kv->value_count()) - 1;
            if (q.klo) {
                std::uint32_t lb = kv->lower_bound(*q.klo);
                bool exact = lb < kv->value_count() && kv->value(lb) == *q.klo;
                lo = (q.lo_inclusive || !exact) ? lb : lb + 1;
            }
            if (q.khi) {
                std::uint32_t lb = kv->lower_bound(*q.khi);
                bool exact = lb < kv->value_count() && kv->value(lb) == *q.khi;
                hi = (q.hi_inclusive && exact) ? lb : static_cast<std::int64_t>(lb) - 1;
            }
            if (lo > hi) return nullptr;
            return std::make_unique<RangeScorer>(core.doc_count(), kv, lo, hi, boost);
        }
        case Query::Kind::Bool:
            return build_bool(q, seg, boost);
    }
    return nullptr;
}

ScorerPtr Searcher::build_bool(const Query& q, const Snapshot::Segment& seg, double boost) {
    std::vector<ScorerPtr> must, filter, should, must_not;
    for (const auto& c : q.clauses) {
        ScorerPtr s = build(*c.query, seg, boost);
        switch (c.occur) {
            case Occur::Must:
                if (!s) return nullptr;
                must.push_back(std::move(s));
                break;
            case Occur::Filter:
                if (!s) return nullptr;
                filter.push_back(std::move(s));
                break;
            case Occur::Should:
                if (s) should.push_back(std::move(s));
                break;
            case Occur::MustNot:
                if (s) must_not.push_back(std::move(s));
                break;
        }
    }
    ScorerPtr main;
    if (must.empty() && filter.empty()) {
        if (should.empty()) return nullptr;
        main = should.size() == 1 ? std::move(should[0]) : std::make_unique<DisjunctionScorer>(std::move(should));
    } else {
        if (must.size() == 1 && filter.empty())
            main = std::move(must[0]);
        else
            main = std::make_unique<ConjunctionScorer>(std::move(must), std::move(filter));
        if (!should.empty()) {
            ScorerPtr opt =
                should.size() == 1 ? std::move(should[0]) : std::make_unique<DisjunctionScorer>(std::move(should));
            main = std::make_unique<ReqOptScorer>(std::move(main), std::move(opt));
        }
    }
    if (!must_not.empty()) {
        ScorerPtr ex =
            must_not.size() == 1 ? std::move(must_not[0]) : std::make_unique<DisjunctionScorer>(std::move(must_not));
        main = std::make_unique<ReqExclScorer>(std::move(main), std::move(ex));
    }
    return main;
}

// ------------------------------------------------------------------ search

std::vector<std::pair<std::uint64_t, double>> Searcher::all_matches(const QueryPtr& query) {
    std::vector<std::pair<std::uint64_t, double>> out;
    QueryPtr q = rewrite(query);
    for (const auto& seg : snap_->segments()) {
        ScorerPtr s = build(*q, seg, 1.0);
        if (!s) continue;
        for (DocId d = s->next(); d != kNoMoreDocs; d = s->next())
            if (!seg.is_deleted(d)) out.emplace_back(seg.base + d, s->score());
    }
    return out;
}

std::uint64_t Searcher::count(const QueryPtr& q) {
    return all_matches(q).size();
}

void Searcher::collect_highlight_terms(const Query& q, std::map<std::uint32_t, HighlightTerms>& out) const {
    switch (q.kind) {
        case Query::Kind::Term:
            out[q.field].exact.insert(q.term);
            break;
        case Query::Kind::Phrase:
            for (const auto& t : q.terms) out[q.field].exact.insert(t);
            break;
        case Query::Kind::Prefix:
            out[q.field].prefixes.push_back(q.term);
            break;
        case Query::Kind::Bool:
            for (const auto& c : q.clauses)
                if (c.occur != Occur::MustNot) collect_highlight_terms(*c.query, out);
            break;
        default:
            break;
    }
}

namespace {

struct SortValue {
    bool missing = true;
    bool numeric = true;
    double num = 0;
    std::string str;
};

struct Candidate {
    std::uint64_t doc;
    double score;
    std::vector<SortValue> keys;
};

// a ranks before b?
bool ranks_before(const Candidate& a, const Candidate& b, const std::vector<SortKey>& sort) {
    if (sort.empty()) {
        if (a.score != b.score) return a.score > b.score;
        return a.doc < b.doc;
    }
    for (std::size_t i = 0; i < sort.size(); ++i) {
        const SortValue& x = a.keys[i];
        const SortValue& y = b.keys[i];
        if (x.missing != y.missing) return !x.missing;  // missing values last
        if (x.missing) continue;
        int c = 0;
        if (x.numeric)
            c = x.num < y.num ? -1 : (x.num > y.num ? 1 : 0);
        else
            c = x.str < y.str ? -1 : (x.str > y.str ? 1 : 0);
        if (c != 0) return sort[i].descending ? c > 0 : c < 0;
    }
    if (a.score != b.score) return a.score > b.score;
    return a.doc < b.doc;
}

}  // namespace

SearchResult Searcher::search(const SearchRequest& req) {
    SearchResult res;
    const Schema& schema = snap_->schema();
    QueryPtr q = req.parsed ? req.parsed : parse(req.query);
    if (!req.filter.empty() || req.parsed_filter) {
        QueryPtr f = req.parsed_filter ? req.parsed_filter : parse(req.filter);
        q = simplify(Query::make_bool({Clause{Occur::Must, q}, Clause{Occur::Filter, f}}));
    }
    q = rewrite(q);
    res.parsed_query = q->to_string(schema);

    // Validate sort and facet fields up front.
    struct SortField {
        bool by_score = false;
        const FieldDef* def = nullptr;
    };
    std::vector<SortField> sort_fields;
    for (const auto& s : req.sort) {
        SortField sf;
        if (s.field == "_score") {
            sf.by_score = true;
        } else {
            sf.def = schema.field(s.field);
            if (!sf.def || sf.def->type == FieldType::Text)
                throw Error("cannot sort on field '" + s.field + "' (needs a keyword or numeric field)");
        }
        sort_fields.push_back(sf);
    }
    std::vector<const FieldDef*> facet_fields;
    for (const auto& f : req.facets) {
        const FieldDef* def = schema.field(f.field);
        if (!def || def->type != FieldType::Keyword)
            throw Error("cannot facet on field '" + f.field + "' (needs a keyword field)");
        facet_fields.push_back(def);
    }

    const std::size_t want = req.k + req.offset;
    auto worse = [&](const Candidate& a, const Candidate& b) { return ranks_before(a, b, req.sort); };
    // Max-heap on "ranks before" keeps the worst candidate on top.
    std::priority_queue<Candidate, std::vector<Candidate>, decltype(worse)> heap(worse);
    std::vector<std::unordered_map<std::string, std::uint64_t>> facet_counts(facet_fields.size());
    std::vector<std::uint64_t> facet_missing(facet_fields.size(), 0);

    bool is_disjunction =
        q->kind == Query::Kind::Term || q->kind == Query::Kind::Phrase ||
        (q->kind == Query::Kind::Bool && q->boost == 1.0 &&
         std::all_of(q->clauses.begin(), q->clauses.end(), [](const Clause& c) { return c.occur == Occur::Should; }));
    bool use_wand = req.sort.empty() && req.facets.empty() && !req.exact_total && want > 0 && is_disjunction;

    auto offer = [&](Candidate&& c) {
        if (want == 0) return;
        if (heap.size() < want) {
            heap.push(std::move(c));
        } else if (ranks_before(c, heap.top(), req.sort)) {
            heap.pop();
            heap.push(std::move(c));
        }
    };

    for (const auto& seg : snap_->segments()) {
        const SegmentCore& core = *seg.core;
        if (use_wand) {
            std::vector<ScorerPtr> owned;
            if (q->kind == Query::Kind::Bool) {
                for (const auto& c : q->clauses)
                    if (auto s = build(*c.query, seg, 1.0)) owned.push_back(std::move(s));
            } else if (auto s = build(*q, seg, 1.0)) {
                owned.push_back(std::move(s));
            }
            if (owned.empty()) continue;
            std::vector<Scorer*> subs;
            for (auto& s : owned) subs.push_back(s.get());
            auto threshold = [&]() {
                return heap.size() < want ? -std::numeric_limits<double>::infinity() : heap.top().score;
            };
            auto collect = [&](DocId d, double score) {
                if (seg.is_deleted(d)) return;
                ++res.total;
                if (heap.size() >= want && !(score > heap.top().score)) return;
                offer(Candidate{seg.base + d, score, {}});
            };
            block_max_wand(subs, collect, threshold);
            continue;
        }
        ScorerPtr s = build(*q, seg, 1.0);
        if (!s) continue;
        std::vector<const KeywordValues*> fkv;
        for (auto* def : facet_fields) fkv.push_back(core.keyword_values(def->id));
        std::vector<std::unordered_map<std::int64_t, std::uint64_t>> seg_counts(facet_fields.size());
        for (DocId d = s->next(); d != kNoMoreDocs; d = s->next()) {
            if (seg.is_deleted(d)) continue;
            ++res.total;
            for (std::size_t f = 0; f < fkv.size(); ++f) {
                std::int64_t o = fkv[f] ? fkv[f]->ord(d) : -1;
                if (o < 0)
                    ++facet_missing[f];
                else
                    ++seg_counts[f][o];
            }
            if (want == 0) continue;
            Candidate c{seg.base + d, s->score(), {}};
            if (!req.sort.empty()) {
                for (const auto& sf : sort_fields) {
                    SortValue v;
                    if (sf.by_score) {
                        v.missing = false;
                        v.num = c.score;
                    } else if (sf.def->type == FieldType::Numeric) {
                        const NumericValues* nv = core.numeric_values(sf.def->id);
                        if (nv && nv->has(d)) {
                            v.missing = false;
                            v.num = nv->get(d);
                        }
                    } else {
                        const KeywordValues* kv = core.keyword_values(sf.def->id);
                        std::int64_t o = kv ? kv->ord(d) : -1;
                        if (o >= 0) {
                            v.missing = false;
                            v.numeric = false;
                            v.str = std::string(kv->value(static_cast<std::uint32_t>(o)));
                        }
                    }
                    c.keys.push_back(std::move(v));
                }
            }
            offer(std::move(c));
        }
        for (std::size_t f = 0; f < fkv.size(); ++f)
            for (const auto& [o, n] : seg_counts[f])
                facet_counts[f][std::string(fkv[f]->value(static_cast<std::uint32_t>(o)))] += n;
    }
    // WAND only skips documents once the heap is full, so the count is
    // exact when fewer than k + offset documents matched.
    res.total_exact = !use_wand || res.total < want;

    std::vector<Candidate> ranked;
    while (!heap.empty()) {
        ranked.push_back(heap.top());
        heap.pop();
    }
    std::reverse(ranked.begin(), ranked.end());

    std::map<std::uint32_t, HighlightTerms> hl_terms;
    if (!req.highlight.empty()) collect_highlight_terms(*q, hl_terms);

    for (std::size_t i = req.offset; i < ranked.size(); ++i) {
        const Candidate& c = ranked[i];
        Hit h;
        h.doc = c.doc;
        h.score = c.score;
        for (std::size_t k = 0; k < c.keys.size(); ++k) {
            const SortValue& v = c.keys[k];
            if (v.missing)
                h.sort_values.emplace_back();
            else if (v.numeric)
                h.sort_values.emplace_back(v.num);
            else
                h.sort_values.emplace_back(v.str);
        }
        // The id comes from doc values; the stored source is only read
        // when it is returned or needed for highlighting.
        const Snapshot::Segment* seg = nullptr;
        for (const auto& sg : snap_->segments())
            if (c.doc >= sg.base && c.doc < sg.base + sg.core->doc_count()) seg = &sg;
        DocId local = static_cast<DocId>(c.doc - seg->base);
        if (const KeywordValues* ids = seg->core->keyword_values(Schema::kIdField)) {
            std::int64_t o = ids->ord(local);
            if (o >= 0) h.id = std::string(ids->value(static_cast<std::uint32_t>(o)));
        }
        if (!req.load_source && req.highlight.empty()) {
            res.hits.push_back(std::move(h));
            continue;
        }
        std::string src = seg->core->stored(local);
        json::Value doc = req.highlight.empty() ? json::Value() : json::parse(src);
        if (h.id.empty() && !req.highlight.empty()) h.id = doc.get_string("id");
        for (const auto& fname : req.highlight) {
            const FieldDef* def = schema.field(fname);
            if (!def || def->type != FieldType::Text) continue;
            const json::Value* v = doc.find(fname);
            if (!v) continue;
            std::vector<std::string> values;
            if (v->is_string()) values.push_back(v->as_string());
            if (v->is_array())
                for (const auto& e : v->as_array())
                    if (e.is_string()) values.push_back(e.as_string());
            if (values.empty()) continue;
            const HighlightTerms& terms = hl_terms[def->id];
            Highlight best;
            bool found = false;
            for (const auto& val : values) {
                Highlight hl = highlight(val, schema.analyzer(def->id), terms, req.fragment_size);
                if (!hl.offsets.empty()) {
                    best = std::move(hl);
                    found = true;
                    break;
                }
                if (!found && best.snippet.empty()) best = std::move(hl);
            }
            h.highlights.emplace_back(fname, std::move(best));
        }
        if (req.load_source) h.source = std::move(src);
        res.hits.push_back(std::move(h));
    }

    for (std::size_t f = 0; f < facet_fields.size(); ++f) {
        FacetResult fr;
        fr.field = facet_fields[f]->name;
        std::vector<std::pair<std::string, std::uint64_t>> v(facet_counts[f].begin(), facet_counts[f].end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::size_t size = req.facets[f].size;
        for (std::size_t i = 0; i < v.size(); ++i) {
            if (i < size)
                fr.values.push_back(v[i]);
            else
                fr.other += v[i].second;
        }
        fr.missing = facet_missing[f];
        res.facets.push_back(std::move(fr));
    }
    return res;
}

}  // namespace tarn
