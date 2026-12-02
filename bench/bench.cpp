// Indexing and query benchmark.
//
//   tarn_bench --corpus corpus.jsonl --dir /tmp/bench.tarn [--queries 200]
//              [--text-field body] [--schema schema.json]
//
// Indexes the corpus into a fresh directory (wiping it first), reports
// throughput and index size, then runs several query types and prints
// latency percentiles. Queries are built from words sampled from the
// corpus, split by document frequency.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "index/index.h"
#include "search/searcher.h"
#include "util/file.h"
#include "util/json.h"

using namespace tarn;
using Clock = std::chrono::steady_clock;

namespace {

const char* arg(int argc, char** argv, const char* name, const char* def) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct Stats {
    double p50, p90, p99, mean;
    double hits;
};

Stats summarize(std::vector<double> v, double hits) {
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) {
        return v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size() - 1) + 0.5))];
    };
    double sum = 0;
    for (double x : v) sum += x;
    return {pct(0.5), pct(0.9), pct(0.99), sum / static_cast<double>(v.size()), hits};
}

std::uint64_t dir_bytes(const std::string& dir) {
    std::uint64_t n = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir))
        if (e.is_regular_file() && e.path().filename().string().rfind("wal_", 0) != 0) n += e.file_size();
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    std::string corpus = arg(argc, argv, "--corpus", "");
    std::string dir = arg(argc, argv, "--dir", "");
    std::string field = arg(argc, argv, "--text-field", "body");
    std::string schema_path = arg(argc, argv, "--schema", "");
    int nq = std::atoi(arg(argc, argv, "--queries", "200"));
    if (corpus.empty() || dir.empty()) {
        std::fprintf(stderr, "usage: tarn_bench --corpus file.jsonl --dir index_dir [--queries N]\n");
        return 1;
    }
    std::filesystem::remove_all(dir);

    // ---------------------------------------------------------- indexing
    IndexOptions o;
    o.wal_sync = WalSync::OnCommit;
    if (!schema_path.empty())
        o.schema = json::parse(fs::read_file(schema_path));
    else
        o.schema = json::parse(R"({"fields":{"title":{"type":"text","analyzer":"english"},
            "body":{"type":"text","analyzer":"english"},"tag":{"type":"keyword"},
            "price":{"type":"numeric"},"year":{"type":"numeric"}}})");
    std::uint64_t raw_bytes = std::filesystem::file_size(corpus);
    std::ifstream in(corpus);
    std::vector<std::string> sample_texts;
    std::mt19937_64 rng(7);
    auto t0 = Clock::now();
    std::size_t docs = 0;
    {
        auto idx = Index::open(dir, o);
        std::vector<json::Value> batch;
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            batch.push_back(json::parse(line));
            if (sample_texts.size() < 2000 && rng() % 20 == 0) sample_texts.push_back(batch.back().get_string(field));
            if (batch.size() == 1000) {
                idx->add_batch(batch);
                docs += batch.size();
                batch.clear();
            }
        }
        idx->add_batch(batch);
        docs += batch.size();
        idx->commit();
        double index_ms = ms_since(t0);
        idx->wait_for_merges();
        idx->commit();
        double total_ms = ms_since(t0);
        auto st = idx->stats();
        std::printf("## Indexing\n\n");
        std::printf("| metric | value |\n|---|---|\n");
        std::printf("| documents | %zu |\n", docs);
        std::printf("| corpus size | %.1f MB |\n", static_cast<double>(raw_bytes) / 1e6);
        std::printf("| index + commit time | %.2f s |\n", index_ms / 1000);
        std::printf("| throughput | %.0f docs/s, %.1f MB/s |\n", static_cast<double>(docs) / (index_ms / 1000),
                    static_cast<double>(raw_bytes) / 1e6 / (index_ms / 1000));
        std::printf("| time incl. background merges | %.2f s |\n", total_ms / 1000);
        std::printf("| segments after merges | %zu |\n", st.segments.size());
        std::printf("| index size | %.1f MB (%.0f%% of input) |\n", static_cast<double>(dir_bytes(dir)) / 1e6,
                    100.0 * static_cast<double>(dir_bytes(dir)) / static_cast<double>(raw_bytes));
        auto m0 = Clock::now();
        idx->force_merge(1);
        idx->commit();
        std::printf("| force merge to 1 segment | %.2f s |\n", ms_since(m0) / 1000);
        std::printf("| index size, 1 segment | %.1f MB |\n", static_cast<double>(dir_bytes(dir)) / 1e6);
        auto c0 = Clock::now();
        auto problems = Index::check(dir);
        std::printf("| `check` (all checksums + decode) | %.2f s, %zu problems |\n\n", ms_since(c0) / 1000,
                    problems.size());
    }

    // ----------------------------------------------------------- queries
    IndexOptions ro;
    ro.read_only = true;
    auto idx = Index::open(dir, ro);
    auto snap = idx->snapshot();
    Searcher probe(snap);
    const FieldDef* fdef = snap->schema().field(field);
    if (!fdef) {
        std::fprintf(stderr, "no field %s\n", field.c_str());
        return 1;
    }
    // Analyzed words with their document frequency.
    std::map<std::string, std::uint64_t> dfs;
    std::vector<std::pair<std::string, std::string>> bigrams;
    const Analyzer& an = snap->schema().analyzer(fdef->id);
    for (const auto& t : sample_texts) {
        std::vector<Token> toks;
        an.analyze(t, toks);
        for (std::size_t i = 0; i < toks.size(); ++i) {
            dfs[toks[i].text] = 0;
            if (i + 1 < toks.size() && toks[i + 1].position == toks[i].position + 1 && rng() % 50 == 0)
                bigrams.emplace_back(toks[i].text, toks[i + 1].text);
        }
    }
    std::vector<std::pair<std::uint64_t, std::string>> by_df;
    for (auto& [w, df] : dfs) {
        df = probe.doc_freq(fdef->id, w);
        by_df.emplace_back(df, w);
    }
    std::sort(by_df.rbegin(), by_df.rend());
    auto band = [&](double lo, double hi) {
        std::vector<std::string> out;
        std::size_t a = static_cast<std::size_t>(lo * static_cast<double>(by_df.size()));
        std::size_t b = static_cast<std::size_t>(hi * static_cast<double>(by_df.size()));
        for (std::size_t i = a; i < b && i < by_df.size(); ++i) out.push_back(by_df[i].second);
        return out;
    };
    auto common = band(0.0, 0.01);
    auto medium = band(0.05, 0.2);
    auto rare = band(0.5, 0.9);
    auto pick = [&](const std::vector<std::string>& v) { return v[rng() % v.size()]; };
    const std::string f = field + ":";

    struct QType {
        std::string name;
        std::function<SearchRequest()> make;
    };
    std::vector<QType> types = {
        {"term, common word",
         [&] {
             SearchRequest r;
             r.query = f + pick(common);
             return r;
         }},
        {"term, medium word",
         [&] {
             SearchRequest r;
             r.query = f + pick(medium);
             return r;
         }},
        {"term, rare word",
         [&] {
             SearchRequest r;
             r.query = f + pick(rare);
             return r;
         }},
        {"term, rare word, ids only (no stored fields)",
         [&] {
             SearchRequest r;
             r.query = f + pick(rare);
             r.load_source = false;
             return r;
         }},
        {"OR, 2 words (block-max WAND)",
         [&] {
             SearchRequest r;
             r.query = f + pick(common) + " " + f + pick(medium);
             return r;
         }},
        {"OR, 2 words (exhaustive)",
         [&] {
             SearchRequest r;
             r.query = f + pick(common) + " " + f + pick(medium);
             r.exact_total = true;
             return r;
         }},
        {"OR, 4 words (block-max WAND)",
         [&] {
             SearchRequest r;
             r.query = f + pick(common) + " " + f + pick(medium) + " " + f + pick(medium) + " " + f + pick(rare);
             return r;
         }},
        {"OR, 4 words (exhaustive)",
         [&] {
             SearchRequest r;
             r.query = f + pick(common) + " " + f + pick(medium) + " " + f + pick(medium) + " " + f + pick(rare);
             r.exact_total = true;
             return r;
         }},
        {"AND, 2 words",
         [&] {
             SearchRequest r;
             r.query = "+" + f + pick(common) + " +" + f + pick(medium);
             return r;
         }},
        {"phrase, 2 words",
         [&] {
             SearchRequest r;
             auto& b = bigrams[rng() % bigrams.size()];
             r.query = f + "\"" + b.first + " " + b.second + "\"";
             return r;
         }},
        {"prefix (3 chars)",
         [&] {
             SearchRequest r;
             r.query = f + pick(medium).substr(0, 3) + "*";
             return r;
         }},
        {"fuzzy ~1",
         [&] {
             SearchRequest r;
             std::string w = pick(medium);
             if (w.size() > 3) w[w.size() / 2] = 'x';
             r.query = f + w + "~1";
             return r;
         }},
        {"term + range filter + sort by price",
         [&] {
             SearchRequest r;
             r.query = f + pick(common);
             r.filter = "year:[1980 TO 1999]";
             r.sort = {{"price", true}};
             return r;
         }},
        {"term + facet on tag",
         [&] {
             SearchRequest r;
             r.query = f + pick(common);
             r.facets = {{"tag", 10}};
             return r;
         }},
    };
    std::printf("## Queries (top 10, %d queries per type, 1 segment, warm page cache)\n\n", nq);
    std::printf("| query type | p50 ms | p90 ms | p99 ms | mean ms | mean hits |\n|---|---|---|---|---|---|\n");
    for (auto& qt : types) {
        std::vector<double> lat;
        double hits = 0;
        // Warm up.
        for (int i = 0; i < 5; ++i) {
            Searcher s(snap);
            s.search(qt.make());
        }
        for (int i = 0; i < nq; ++i) {
            SearchRequest r = qt.make();
            r.k = 10;
            auto q0 = Clock::now();
            Searcher s(snap);
            auto res = s.search(r);
            lat.push_back(ms_since(q0));
            hits += static_cast<double>(res.total);
        }
        Stats st = summarize(lat, hits / nq);
        std::printf("| %s | %.3f | %.3f | %.3f | %.3f | %.0f |\n", qt.name.c_str(), st.p50, st.p90, st.p99, st.mean,
                    st.hits);
    }
    std::printf("\nWAND rows count only the documents that were scored, so their hit counts are lower bounds.\n");
    return 0;
}
