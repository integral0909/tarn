#pragma once

// Brute-force reference implementation of query evaluation, used by the
// model-based tests. It works directly on JSON documents and the query
// tree, without any index structures.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "index/schema.h"
#include "search/levenshtein.h"
#include "search/query.h"
#include "search/scorer.h"
#include "util/json.h"

namespace reference {

using namespace tarn;

struct Doc {
    std::string id;
    json::Value source;
    std::map<std::uint32_t, std::vector<Token>> tokens;
    std::map<std::uint32_t, double> numbers;
    std::map<std::uint32_t, std::string> keywords;
};

class Model {
public:
    explicit Model(const Schema& schema) : schema_(schema) {}

    void set_docs(const std::map<std::string, json::Value>& docs) {
        docs_.clear();
        dc_cache_.clear();
        avg_cache_.clear();
        df_cache_.clear();
        fuzzy_cache_.clear();
        for (const auto& [id, src] : docs) {
            Doc d;
            d.id = id;
            d.source = src;
            AnalyzedDoc ad = schema_.analyze_const(src);
            for (auto& f : ad.fields) {
                if (!f.tokens.empty()) d.tokens[f.field] = f.tokens;
                if (f.numeric_dv) d.numbers[f.field] = *f.numeric_dv;
                if (f.keyword_dv) d.keywords[f.field] = *f.keyword_dv;
            }
            docs_.push_back(std::move(d));
        }
    }

    // id -> score of every matching document.
    std::map<std::string, double> evaluate(const QueryPtr& q) const {
        std::map<std::string, double> out;
        for (const auto& d : docs_)
            if (auto s = eval(*q, d, 1.0)) out[d.id] = *s;
        return out;
    }

    const std::vector<Doc>& docs() const { return docs_; }

private:
    bool is_text(std::uint32_t f) const { return schema_.field(f)->type == FieldType::Text; }

    double doc_count(std::uint32_t f) const {
        if (auto it = dc_cache_.find(f); it != dc_cache_.end()) return it->second;
        double n = 0;
        for (const auto& d : docs_)
            if (d.tokens.count(f)) ++n;
        dc_cache_[f] = n;
        return n;
    }
    double avg_len(std::uint32_t f) const {
        if (auto it = avg_cache_.find(f); it != avg_cache_.end()) return it->second;
        double n = doc_count(f);
        if (n == 0) return 1;
        double sum = 0;
        for (const auto& d : docs_)
            if (auto it = d.tokens.find(f); it != d.tokens.end()) sum += static_cast<double>(it->second.size());
        avg_cache_[f] = sum / n;
        return sum / n;
    }
    double df(std::uint32_t f, const std::string& t) const {
        auto key = std::make_pair(f, t);
        if (auto it = df_cache_.find(key); it != df_cache_.end()) return it->second;
        double n = 0;
        for (const auto& d : docs_)
            if (tf(d, f, t) > 0) ++n;
        df_cache_[key] = n;
        return n;
    }
    static double tf(const Doc& d, std::uint32_t f, const std::string& t) {
        auto it = d.tokens.find(f);
        if (it == d.tokens.end()) return 0;
        double n = 0;
        for (const auto& tok : it->second)
            if (tok.text == t) ++n;
        return n;
    }
    double len(const Doc& d, std::uint32_t f) const {
        if (!is_text(f)) return 1;  // keyword fields keep no norms
        auto it = d.tokens.find(f);
        return it == d.tokens.end() ? 0 : static_cast<double>(it->second.size());
    }
    double weight(std::uint32_t f, const std::string& t, double boost) const {
        return boost * Bm25::idf(doc_count(f), df(f, t));
    }

    std::vector<std::string> fuzzy_terms(const Query& q) const {
        auto key = std::make_tuple(q.field, q.term, q.max_edits);
        if (auto it = fuzzy_cache_.find(key); it != fuzzy_cache_.end()) return it->second;
        std::map<std::string, int> found;
        for (const auto& d : docs_)
            if (auto it = d.tokens.find(q.field); it != d.tokens.end())
                for (const auto& tok : it->second) {
                    int dist = edit_distance(tok.text, q.term);
                    if (dist <= q.max_edits) found[tok.text] = dist;
                }
        std::vector<std::tuple<int, double, std::string>> c;
        for (const auto& [t, dist] : found) c.emplace_back(dist, -df(q.field, t), t);
        std::sort(c.begin(), c.end());
        std::vector<std::string> out;
        for (std::size_t i = 0; i < c.size() && i < 50; ++i) out.push_back(std::get<2>(c[i]));
        fuzzy_cache_[key] = out;
        return out;
    }

    std::optional<double> eval(const Query& q, const Doc& d, double boost) const {
        boost *= q.boost;
        Bm25 bm;
        switch (q.kind) {
            case Query::Kind::None:
                return std::nullopt;
            case Query::Kind::All:
                return boost;
            case Query::Kind::Term: {
                double f = tf(d, q.field, q.term);
                if (f == 0) return std::nullopt;
                return weight(q.field, q.term, boost) * bm.tf_norm(f, len(d, q.field), avg_len(q.field));
            }
            case Query::Kind::Phrase: {
                auto it = d.tokens.find(q.field);
                if (it == d.tokens.end()) return std::nullopt;
                std::vector<std::vector<std::uint32_t>> pos(q.terms.size());
                for (const auto& tok : it->second)
                    for (std::size_t i = 0; i < q.terms.size(); ++i)
                        if (tok.text == q.terms[i]) pos[i].push_back(tok.position);
                for (auto& p : pos) {
                    if (p.empty()) return std::nullopt;
                    std::sort(p.begin(), p.end());
                }
                double freq = 0;
                for (std::uint32_t s : pos[0]) {
                    bool ok = true;
                    for (std::size_t i = 1; i < pos.size() && ok; ++i) {
                        long want = static_cast<long>(s) + q.positions[i] - q.positions[0];
                        bool any = false;
                        for (std::uint32_t p : pos[i])
                            if (std::labs(static_cast<long>(p) - want) <= static_cast<long>(q.slop)) any = true;
                        ok = any;
                    }
                    if (ok) ++freq;
                }
                if (freq == 0) return std::nullopt;
                double w = 0;
                for (const auto& t : q.terms) w += weight(q.field, t, boost);
                return w * bm.tf_norm(freq, len(d, q.field), avg_len(q.field));
            }
            case Query::Kind::Prefix: {
                auto it = d.tokens.find(q.field);
                if (it == d.tokens.end()) return std::nullopt;
                for (const auto& tok : it->second)
                    if (tok.text.compare(0, q.term.size(), q.term) == 0) return boost;
                return std::nullopt;
            }
            case Query::Kind::Fuzzy: {
                std::optional<double> sum;
                for (const auto& t : fuzzy_terms(q)) {
                    double f = tf(d, q.field, t);
                    if (f == 0) continue;
                    sum =
                        sum.value_or(0) + weight(q.field, t, boost) * bm.tf_norm(f, len(d, q.field), avg_len(q.field));
                }
                return sum;
            }
            case Query::Kind::Range: {
                if (q.numeric) {
                    auto it = d.numbers.find(q.field);
                    if (it == d.numbers.end()) return std::nullopt;
                    double v = it->second;
                    if (q.lo && (q.lo_inclusive ? v < *q.lo : v <= *q.lo)) return std::nullopt;
                    if (q.hi && (q.hi_inclusive ? v > *q.hi : v >= *q.hi)) return std::nullopt;
                    return boost;
                }
                auto it = d.keywords.find(q.field);
                if (it == d.keywords.end()) return std::nullopt;
                const std::string& v = it->second;
                if (q.klo && (q.lo_inclusive ? v < *q.klo : v <= *q.klo)) return std::nullopt;
                if (q.khi && (q.hi_inclusive ? v > *q.khi : v >= *q.khi)) return std::nullopt;
                return boost;
            }
            case Query::Kind::Bool: {
                double score = 0;
                std::uint32_t should = 0;
                for (const auto& c : q.clauses) {
                    auto s = eval(*c.query, d, boost);
                    switch (c.occur) {
                        case Occur::Must:
                            if (!s) return std::nullopt;
                            score += *s;
                            break;
                        case Occur::Filter:
                            if (!s) return std::nullopt;
                            break;
                        case Occur::MustNot:
                            if (s) return std::nullopt;
                            break;
                        case Occur::Should:
                            if (s) {
                                score += *s;
                                ++should;
                            }
                            break;
                    }
                }
                if (should < q.min_should) return std::nullopt;
                return score;
            }
        }
        return std::nullopt;
    }

    const Schema& schema_;
    std::vector<Doc> docs_;
    mutable std::map<std::uint32_t, double> dc_cache_;
    mutable std::map<std::uint32_t, double> avg_cache_;
    mutable std::map<std::pair<std::uint32_t, std::string>, double> df_cache_;
    mutable std::map<std::tuple<std::uint32_t, std::string, int>, std::vector<std::string>> fuzzy_cache_;
};

}  // namespace reference
