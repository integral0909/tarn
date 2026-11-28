#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "index/index.h"
#include "search/highlight.h"
#include "search/query.h"
#include "search/scorer.h"
#include "util/json.h"

namespace tarn {

struct SortKey {
    std::string field;  // "_score" sorts by relevance
    bool descending = false;
};

struct FacetRequest {
    std::string field;  // a keyword field
    std::size_t size = 10;
};

struct SearchRequest {
    std::string query;
    QueryPtr parsed;     // used instead of query when set
    std::string filter;  // optional non-scoring filter query
    QueryPtr parsed_filter;
    std::size_t k = 10;
    std::size_t offset = 0;
    std::vector<SortKey> sort;  // empty: by score
    std::vector<FacetRequest> facets;
    std::vector<std::string> highlight;
    std::size_t fragment_size = 160;
    bool exact_total = false;  // disable WAND so the total is exact
    bool load_source = true;
};

struct Hit {
    std::uint64_t doc = 0;  // global doc id in the snapshot
    std::string id;
    double score = 0;
    std::vector<json::Value> sort_values;
    std::string source;
    std::vector<std::pair<std::string, Highlight>> highlights;
};

struct FacetResult {
    std::string field;
    std::vector<std::pair<std::string, std::uint64_t>> values;  // by count, then value
    std::uint64_t other = 0;                                    // docs with a value not listed
    std::uint64_t missing = 0;                                  // matching docs without a value
};

struct SearchResult {
    std::uint64_t total = 0;
    bool total_exact = true;  // false when WAND skipped documents
    std::vector<Hit> hits;
    std::vector<FacetResult> facets;
    std::string parsed_query;
};

// Executes queries against one snapshot. Not thread-safe; create one per
// request (it is cheap: it only caches term statistics).
class Searcher {
public:
    static constexpr std::size_t kMaxFuzzyExpansions = 50;

    explicit Searcher(std::shared_ptr<const Snapshot> snapshot, Bm25 bm25 = {});

    QueryPtr parse(std::string_view text) const;
    SearchResult search(const SearchRequest& req);

    // Every matching live document with its score, in global doc order.
    // No WAND, no top-k; used by tests and for counting.
    std::vector<std::pair<std::uint64_t, double>> all_matches(const QueryPtr& q);
    std::uint64_t count(const QueryPtr& q);

    // Expands fuzzy queries into term disjunctions over the snapshot.
    QueryPtr rewrite(const QueryPtr& q);

    const Snapshot& snapshot() const { return *snap_; }

    // Collection statistics (over all segments, deleted docs included).
    double avg_field_length(std::uint32_t field);
    std::uint64_t field_doc_count(std::uint32_t field);
    std::uint64_t doc_freq(std::uint32_t field, const std::string& term);

private:
    ScorerPtr build(const Query& q, const Snapshot::Segment& seg, double boost);
    ScorerPtr build_bool(const Query& q, const Snapshot::Segment& seg, double boost);
    double term_weight(std::uint32_t field, const std::string& term, double boost);
    void collect_highlight_terms(const Query& q, std::map<std::uint32_t, HighlightTerms>& out) const;

    std::shared_ptr<const Snapshot> snap_;
    Bm25 bm25_;
    std::map<std::uint32_t, std::pair<std::uint64_t, std::uint64_t>> field_stats_;  // doc_count, sum_ttf
    std::map<std::pair<std::uint32_t, std::string>, std::uint64_t> df_;
};

// Runs block-max WAND over the given sub-scorers of one segment and feeds
// competitive documents to collect(doc, score). threshold() returns the
// current minimum competitive score (documents must score above it).
template <class Collect, class Threshold>
void block_max_wand(std::vector<Scorer*>& subs, Collect&& collect, Threshold&& threshold);

}  // namespace tarn

#include "search/wand_impl.h"
