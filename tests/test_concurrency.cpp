#include <atomic>
#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "index/index.h"
#include "search/searcher.h"
#include "testing.h"

using namespace tarn;

// One writer adds, updates and deletes documents, refreshes, commits and
// triggers background merges while several readers search snapshots.
// Every snapshot must be internally consistent:
//  * no id appears twice among live documents,
//  * the live document count equals the number of matches of "*",
//  * per-id versions seen by one reader never go backwards.
TEST(concurrency, readers_and_writer_stress) {
    std::string dir = testing::temp_dir("stress");
    IndexOptions o;
    o.max_buffered_docs = 50;
    o.merge.segments_per_tier = 4;
    o.merge.max_merge_at_once = 4;
    o.wal_sync = WalSync::OnCommit;
    o.schema = json::parse(R"({"fields":{"body":{"type":"text"},"version":{"type":"numeric"}}})");
    auto idx = Index::open(dir, o);
    std::atomic<bool> done{false};
    std::atomic<int> errors{0};
    std::atomic<long> searches{0};

    std::thread writer([&] {
        testing::Rng rng(31);
        std::map<int, int> version;
        for (int i = 0; i < 4000; ++i) {
            int id = static_cast<int>(rng() % 500);
            if (rng() % 10 == 0) {
                idx->remove(std::to_string(id));
            } else {
                int v = ++version[id];
                json::Value d = json::Value::object();
                d.set("id", std::to_string(id));
                d.set("body", "doc " + std::to_string(id) + " word" + std::to_string(rng() % 20) + " common");
                d.set("version", v);
                idx->add(d);
            }
            if (i % 97 == 0) idx->refresh();
            if (i % 1000 == 999) idx->commit();
        }
        idx->refresh();
        done = true;
    });

    std::vector<std::thread> readers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&, r] {
            std::map<std::string, double> seen_version;
            std::uint64_t last_snapshot = 0;
            testing::Rng rng(100 + static_cast<unsigned>(r));
            while (!done) {
                auto snap = idx->snapshot();
                if (snap->version() < last_snapshot) ++errors;
                last_snapshot = snap->version();
                Searcher s(snap);
                std::set<std::string> ids;
                std::map<std::string, double> versions;
                std::uint64_t live = 0;
                for (const auto& seg : snap->segments()) {
                    const auto* nv = seg.core->numeric_values(snap->schema().field("version")->id);
                    for (DocId d = 0; d < seg.core->doc_count(); ++d) {
                        if (seg.is_deleted(d)) continue;
                        ++live;
                        std::string id = json::parse(seg.core->stored(d)).get_string("id");
                        if (!ids.insert(id).second) ++errors;
                        if (nv && nv->has(d)) versions[id] = nv->get(d);
                    }
                }
                if (live != snap->live_count()) ++errors;
                if (s.count(s.parse("*")) != live) ++errors;
                for (const auto& [id, v] : versions) {
                    auto it = seen_version.find(id);
                    if (it != seen_version.end() && v < it->second) ++errors;
                    seen_version[id] = v;
                }
                SearchRequest req;
                req.query = "body:word" + std::to_string(rng() % 20) + " body:common";
                req.k = 5;
                auto res = s.search(req);
                if (res.hits.size() > 5) ++errors;
                ++searches;
            }
        });
    }
    writer.join();
    for (auto& t : readers) t.join();
    CHECK_EQ(errors.load(), 0);
    CHECK(searches.load() > 10);
    idx->wait_for_merges();
    CHECK(idx->stats().merges_done > 0);
    idx->commit();
    idx.reset();
    CHECK(Index::check(dir).empty());
    // Everything survives a reopen.
    auto again = Index::open(dir, o);
    Searcher s(again->snapshot());
    CHECK_EQ(s.count(s.parse("*")), again->snapshot()->live_count());
}
