#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "index/index.h"
#include "index/merge_policy.h"
#include "testing.h"
#include "util/file.h"

using namespace tarn;

namespace {

json::Value doc(const std::string& id, const std::string& body, const std::string& tag = "", double price = -1) {
    json::Value d = json::Value::object();
    d.set("id", id);
    d.set("body", body);
    if (!tag.empty()) d.set("tag", tag);
    if (price >= 0) d.set("price", price);
    return d;
}

std::map<std::string, std::string> contents(const Snapshot& s) {
    std::map<std::string, std::string> out;
    for (const auto& seg : s.segments()) {
        for (DocId d = 0; d < seg.core->doc_count(); ++d) {
            if (seg.is_deleted(d)) continue;
            json::Value v = json::parse(seg.core->stored(d));
            std::string id = v.get_string("id");
            if (out.count(id))
                out[id] = "DUPLICATE";
            else
                out[id] = v.get_string("body");
        }
    }
    return out;
}

IndexOptions quiet() {
    IndexOptions o;
    o.background_merges = false;
    return o;
}

std::uint32_t df(const Snapshot& s, const std::string& field, const std::string& term) {
    const FieldDef* f = s.schema().field(field);
    if (!f) return 0;
    std::uint32_t n = 0;
    for (const auto& seg : s.segments()) {
        auto p = seg.core->postings(f->id, term, false);
        if (!p) continue;
        for (DocId d = p->next(); d != kNoMoreDocs; d = p->next())
            if (!seg.is_deleted(d)) ++n;
    }
    return n;
}

}  // namespace

TEST(index, add_refresh_and_read_back) {
    std::string dir = testing::temp_dir("idx");
    auto idx = Index::open(dir, quiet());
    idx->add(doc("1", "the quick brown fox", "animal", 10));
    idx->add(doc("2", "the lazy dog", "animal", 20));
    idx->add(doc("3", "brown bread", "food"));
    auto before = idx->snapshot();
    CHECK_EQ(before->live_count(), 0u);
    idx->refresh();
    auto s = idx->snapshot();
    CHECK_EQ(s->live_count(), 3u);
    CHECK_EQ(df(*s, "body", "brown"), 2u);
    CHECK_EQ(df(*s, "body", "the"), 2u);
    CHECK_EQ(df(*s, "tag", "animal"), 2u);  // dynamic string fields are text fields
    CHECK_EQ(df(*s, "body", "missing"), 0u);
    REQUIRE(s->get("2").has_value());
    CHECK(s->get("2")->find("lazy dog") != std::string::npos);
    CHECK(!s->get("9").has_value());
    CHECK(s->schema().field("price") != nullptr);
    CHECK(s->schema().field("price")->type == FieldType::Numeric);
    // Old snapshot is unchanged.
    CHECK_EQ(before->live_count(), 0u);
}

TEST(index, explicit_schema_and_doc_values) {
    std::string dir = testing::temp_dir("schema");
    IndexOptions o = quiet();
    o.schema = json::parse(R"({"fields":{"title":{"type":"text","analyzer":"english"},
        "tag":{"type":"keyword"},"price":{"type":"numeric"}},"dynamic":false})");
    auto idx = Index::open(dir, o);
    json::Value d = json::parse(R"({"id":"a","title":"Running dogs","tag":["x","y"],"price":3.5,"extra":"ignored"})");
    idx->add(d);
    idx->refresh();
    auto s = idx->snapshot();
    CHECK_EQ(df(*s, "title", "run"), 1u);
    CHECK_EQ(df(*s, "title", "dog"), 1u);
    CHECK_EQ(df(*s, "tag", "x"), 1u);
    CHECK_EQ(df(*s, "tag", "y"), 1u);
    CHECK(s->schema().field("extra") == nullptr);
    const auto& seg = s->segments()[0];
    const auto* kv = seg.core->keyword_values(s->schema().field("tag")->id);
    REQUIRE(kv != nullptr);
    CHECK_EQ(std::string(kv->value(static_cast<std::uint32_t>(kv->ord(0)))), std::string("x"));
    const auto* nv = seg.core->numeric_values(s->schema().field("price")->id);
    REQUIRE(nv != nullptr);
    CHECK_EQ(nv->get(0), 3.5);
    CHECK_THROWS(idx->add(json::parse(R"({"id":"b","price":"cheap"})")));
    CHECK_THROWS(idx->add(json::parse(R"({"title":"no id"})")));
    CHECK_THROWS(idx->add(json::parse(R"([1,2])")));
}

TEST(index, updates_and_deletes) {
    std::string dir = testing::temp_dir("upd");
    auto idx = Index::open(dir, quiet());
    idx->add(doc("1", "version one"));
    idx->add(doc("2", "keep me"));
    idx->refresh();
    idx->add(doc("1", "version two"));  // replaces a doc in a segment
    idx->add(doc("3", "temp"));
    idx->add(doc("3", "temp again"));  // replaces a buffered doc
    CHECK(idx->remove("2"));
    CHECK(!idx->remove("nope"));
    idx->refresh();
    auto c = contents(*idx->snapshot());
    CHECK_EQ(c.size(), 2u);
    CHECK_EQ(c["1"], std::string("version two"));
    CHECK_EQ(c["3"], std::string("temp again"));
    CHECK_EQ(df(*idx->snapshot(), "body", "version"), 1u);
    CHECK(idx->remove("3"));
    idx->refresh();
    CHECK_EQ(contents(*idx->snapshot()).size(), 1u);
}

TEST(index, commit_and_reopen) {
    std::string dir = testing::temp_dir("reopen");
    {
        auto idx = Index::open(dir, quiet());
        for (int i = 0; i < 50; ++i) idx->add(doc(std::to_string(i), "doc number " + std::to_string(i)));
        idx->commit();
        idx->remove("7");
        idx->add(doc("8", "changed"));
        idx->commit();
    }
    {
        auto idx = Index::open(dir, quiet());
        auto c = contents(*idx->snapshot());
        CHECK_EQ(c.size(), 49u);
        CHECK(!c.count("7"));
        CHECK_EQ(c["8"], std::string("changed"));
        CHECK_EQ(idx->stats().commit_generation, 3u);
        CHECK_EQ(idx->stats().wal_records_replayed, 0u);
    }
    CHECK(Index::check(dir).empty());
}

TEST(index, wal_replay_without_commit) {
    std::string dir = testing::temp_dir("wal");
    {
        auto idx = Index::open(dir, quiet());
        idx->add(doc("a", "committed"));
        idx->commit();
        idx->add(doc("b", "only in the log"));
        idx->remove("a");
        idx->refresh();  // segment on disk but not committed
    }
    auto idx = Index::open(dir, quiet());
    auto c = contents(*idx->snapshot());
    CHECK_EQ(c.size(), 1u);
    CHECK_EQ(c["b"], std::string("only in the log"));
    CHECK_EQ(idx->stats().wal_records_replayed, 2u);
}

TEST(index, torn_wal_tail_is_ignored) {
    std::string dir = testing::temp_dir("torn");
    {
        auto idx = Index::open(dir, quiet());
        idx->add(doc("a", "one"));
        idx->add(doc("b", "two"));
    }
    std::string wal;
    for (const auto& n : fs::list_dir(dir))
        if (n.rfind("wal_", 0) == 0 && fs::file_size(fs::join(dir, n)) > 0) wal = n;
    REQUIRE(!wal.empty());
    std::string data = fs::read_file(fs::join(dir, wal));
    fs::write_atomic(fs::join(dir, wal), data.substr(0, data.size() - 3));
    auto problems = Index::check(dir);
    REQUIRE_EQ(problems.size(), 1u);
    CHECK(problems[0].find("torn") != std::string::npos);
    auto idx = Index::open(dir, quiet());
    auto c = contents(*idx->snapshot());
    CHECK_EQ(c.size(), 1u);
    CHECK(c.count("a"));
}

TEST(index, check_detects_corruption) {
    std::string dir = testing::temp_dir("corrupt");
    {
        auto idx = Index::open(dir, quiet());
        for (int i = 0; i < 200; ++i) idx->add(doc(std::to_string(i), "some text " + std::to_string(i * 7)));
        idx->commit();
    }
    CHECK(Index::check(dir).empty());
    std::string victim;
    for (const auto& n : fs::list_dir(dir))
        if (n.size() > 4 && n.substr(n.size() - 4) == ".pst") victim = n;
    REQUIRE(!victim.empty());
    std::string data = fs::read_file(fs::join(dir, victim));
    data[data.size() / 2] ^= 0x10;
    fs::write_atomic(fs::join(dir, victim), data);
    auto problems = Index::check(dir);
    REQUIRE(!problems.empty());
    CHECK(problems[0].find("checksum") != std::string::npos);
}

TEST(index, single_writer_lock) {
    std::string dir = testing::temp_dir("lock");
    auto idx = Index::open(dir, quiet());
    CHECK_THROWS(Index::open(dir, quiet()));
}

TEST(index, unreferenced_files_are_removed) {
    std::string dir = testing::temp_dir("orphans");
    {
        auto idx = Index::open(dir, quiet());
        idx->add(doc("a", "x"));
        idx->commit();
        idx->add(doc("b", "y"));
        idx->refresh();  // uncommitted segment files
    }
    fs::write_atomic(fs::join(dir, "_zz.tim"), "junk");
    fs::write_atomic(fs::join(dir, "notes.txt"), "user file");
    {
        auto idx = Index::open(dir, quiet());
        CHECK(!fs::exists(fs::join(dir, "_zz.tim")));
        CHECK(fs::exists(fs::join(dir, "notes.txt")));
        CHECK_EQ(contents(*idx->snapshot()).size(), 2u);
        idx->commit();
    }
    // After the commit only the files of live segments remain.
    auto idx = Index::open(dir, quiet());
    std::size_t seg_files = 0;
    for (const auto& n : fs::list_dir(dir))
        if (n[0] == '_') ++seg_files;
    CHECK_EQ(seg_files, idx->stats().segments.size() * 6);
}

// ------------------------------------------------------------------- merges

TEST(merge, policy_respects_tiers) {
    MergePolicyOptions o;
    o.segments_per_tier = 4;
    o.max_merge_at_once = 4;
    o.floor_segment_bytes = 1000;
    std::vector<MergeCandidate> segs;
    for (int i = 0; i < 3; ++i) segs.push_back({"_" + std::to_string(i), 1000, 10, 0});
    CHECK(find_merges(segs, o).empty());
    for (int i = 3; i < 12; ++i) segs.push_back({"_" + std::to_string(i), 1000, 10, 0});
    auto m = find_merges(segs, o);
    REQUIRE(!m.empty());
    CHECK(m[0].size() >= 2 && m[0].size() <= 4);
    std::set<std::string> seen;
    for (auto& g : m)
        for (auto& n : g) {
            CHECK(!seen.count(n));
            seen.insert(n);
        }
    // A segment with mostly deleted docs is rewritten alone.
    std::vector<MergeCandidate> dels = {{"_a", 5000, 100, 60}, {"_b", 5000, 100, 0}};
    auto d = find_merges(dels, o);
    REQUIRE_EQ(d.size(), 1u);
    CHECK_EQ(d[0].size(), 1u);
    CHECK_EQ(d[0][0], std::string("_a"));
    // Fully deleted segments are dropped.
    std::vector<MergeCandidate> gone = {{"_x", 100, 5, 5}};
    CHECK_EQ(find_merges(gone, o).size(), 1u);
}

TEST(merge, forced_merge_selection) {
    std::vector<MergeCandidate> segs = {{"_a", 100, 1, 0}, {"_b", 300, 3, 0}, {"_c", 200, 2, 0}};
    auto m = find_forced_merge(segs, 2);
    REQUIRE_EQ(m.size(), 2u);
    CHECK_EQ(m[0], std::string("_a"));
    CHECK_EQ(m[1], std::string("_c"));
    CHECK_EQ(find_forced_merge(segs, 1).size(), 3u);
    CHECK(find_forced_merge(segs, 3).empty());
    std::vector<MergeCandidate> one = {{"_a", 100, 10, 2}};
    CHECK_EQ(find_forced_merge(one, 1).size(), 1u);  // expunge deletes
}

TEST(merge, force_merge_keeps_content) {
    std::string dir = testing::temp_dir("fmerge");
    auto idx = Index::open(dir, quiet());
    std::map<std::string, std::string> want;
    testing::Rng rng(11);
    for (int round = 0; round < 6; ++round) {
        for (int i = 0; i < 40; ++i) {
            std::string id = std::to_string(rng() % 150);
            std::string body = "round" + std::to_string(round) + " word" + std::to_string(rng() % 20);
            idx->add(doc(id, body));
            want[id] = body;
        }
        std::string victim = std::to_string(rng() % 150);
        idx->remove(victim);
        want.erase(victim);
        idx->refresh();
    }
    CHECK(idx->stats().segments.size() >= 6);
    idx->force_merge(1);
    idx->refresh();
    CHECK_EQ(idx->stats().segments.size(), 1u);
    CHECK_EQ(idx->stats().deleted, 0u);
    CHECK(contents(*idx->snapshot()) == want);
    idx->commit();
    CHECK(Index::check(dir).empty());
    std::size_t seg_files = 0;
    for (const auto& n : fs::list_dir(dir))
        if (n[0] == '_') ++seg_files;
    CHECK_EQ(seg_files, 6u);
}

TEST(merge, background_merges_reduce_segments) {
    std::string dir = testing::temp_dir("bgmerge");
    IndexOptions o;
    o.merge.segments_per_tier = 3;
    o.merge.max_merge_at_once = 3;
    o.max_buffered_docs = 10;
    auto idx = Index::open(dir, o);
    for (int i = 0; i < 400; ++i) idx->add(doc(std::to_string(i), "text " + std::to_string(i % 13)));
    idx->refresh();
    idx->wait_for_merges();
    auto st = idx->stats();
    CHECK(st.merges_done > 0);
    CHECK(st.segments.size() < 40);
    idx->refresh();
    CHECK_EQ(contents(*idx->snapshot()).size(), 400u);
    CHECK_EQ(df(*idx->snapshot(), "body", "3"), 31u);
}

// -------------------------------------------------------- crash recovery

namespace {

struct Op {
    enum Kind { Add, Remove, Commit, Refresh } kind;
    std::string id;
    std::string body;
};

std::map<std::string, std::string> apply_model(const std::vector<Op>& ops, std::size_t n) {
    std::map<std::string, std::string> m;
    for (std::size_t i = 0; i < n && i < ops.size(); ++i) {
        if (ops[i].kind == Op::Add) m[ops[i].id] = ops[i].body;
        if (ops[i].kind == Op::Remove) m.erase(ops[i].id);
    }
    return m;
}

std::size_t run_ops(Index& idx, const std::vector<Op>& ops) {
    std::size_t done = 0;
    try {
        for (const auto& op : ops) {
            switch (op.kind) {
                case Op::Add:
                    idx.add(doc(op.id, op.body));
                    break;
                case Op::Remove:
                    idx.remove(op.id);
                    break;
                case Op::Commit:
                    idx.commit();
                    break;
                case Op::Refresh:
                    idx.refresh();
                    break;
            }
            ++done;
        }
    } catch (const fs::InjectedFault&) {
    }
    return done;
}

}  // namespace

TEST(recovery, crash_at_every_write_point) {
    testing::Rng rng(12);
    std::vector<Op> ops;
    for (int i = 0; i < 40; ++i) {
        int r = static_cast<int>(rng() % 10);
        std::string id = std::to_string(rng() % 12);
        if (r < 6)
            ops.push_back({Op::Add, id, "body " + std::to_string(i)});
        else if (r < 7)
            ops.push_back({Op::Remove, id, ""});
        else if (r < 9)
            ops.push_back({Op::Commit, "", ""});
        else
            ops.push_back({Op::Refresh, "", ""});
    }
    // Count durable operations in a clean run.
    long total = 0;
    {
        std::string dir = testing::temp_dir("crash-count");
        auto idx = Index::open(dir, quiet());
        fs::FaultInjector::arm(1L << 40);
        run_ops(*idx, ops);
        total = fs::FaultInjector::ops();
        fs::FaultInjector::disarm();
    }
    REQUIRE(total > 50);
    int checked = 0;
    for (long k = 0; k < total; k += 1) {
        std::string dir = testing::temp_dir("crash");
        std::size_t done;
        {
            auto idx = Index::open(dir, quiet());
            fs::FaultInjector::arm(k);
            done = run_ops(*idx, ops);
        }
        bool tripped = fs::FaultInjector::tripped();
        fs::FaultInjector::disarm();
        if (!tripped) continue;
        auto before = apply_model(ops, done);
        auto after = apply_model(ops, done + 1);
        std::map<std::string, std::string> got;
        try {
            auto idx = Index::open(dir, quiet());
            got = contents(*idx->snapshot());
        } catch (const std::exception& e) {
            CHECK_EQ(std::string("reopen failed at fault ") + std::to_string(k) + ": " + e.what(), std::string(""));
            break;
        }
        if (!(got == before || got == after)) {
            CHECK_EQ(std::string("state mismatch at fault point ") + std::to_string(k), std::string(""));
            break;
        }
        for (const auto& p : Index::check(dir))
            if (p.find("torn") == std::string::npos) CHECK_EQ(p, std::string(""));
        ++checked;
        std::filesystem::remove_all(dir);
    }
    CHECK(checked > 50);
}

TEST(recovery, crash_during_merge_and_commit_keeps_data) {
    for (long k = 0; k < 400; k += 7) {
        std::string dir = testing::temp_dir("crash-merge");
        {
            auto idx = Index::open(dir, quiet());
            for (int i = 0; i < 60; ++i) {
                idx->add(doc(std::to_string(i), "word" + std::to_string(i % 5)));
                if (i % 10 == 9) idx->refresh();
            }
            idx->commit();
            idx->remove("3");
            fs::FaultInjector::arm(k);
            try {
                idx->force_merge(1);
                idx->commit();
            } catch (const fs::InjectedFault&) {
            }
        }
        fs::FaultInjector::disarm();
        auto idx = Index::open(dir, quiet());
        auto c = contents(*idx->snapshot());
        CHECK_EQ(c.size(), 59u);
        CHECK(!c.count("3"));
        std::filesystem::remove_all(dir);
    }
}

TEST(index, old_snapshot_survives_merge_and_commit) {
    std::string dir = testing::temp_dir("isolation");
    auto idx = Index::open(dir, quiet());
    for (int i = 0; i < 30; ++i) {
        idx->add(doc(std::to_string(i), "word" + std::to_string(i % 3)));
        if (i % 10 == 9) idx->refresh();
    }
    idx->commit();
    auto old = idx->snapshot();
    REQUIRE_EQ(old->segments().size(), 3u);
    idx->remove("4");
    idx->force_merge(1);
    idx->refresh();
    idx->commit();
    // The merged-away segments are gone from the index but the old
    // snapshot still reads them, including the now deleted document.
    CHECK_EQ(idx->snapshot()->segments().size(), 1u);
    CHECK_EQ(idx->snapshot()->live_count(), 29u);
    CHECK_EQ(old->live_count(), 30u);
    REQUIRE(old->get("4").has_value());
    CHECK(old->get("4")->find("word1") != std::string::npos);
    CHECK_EQ(df(*old, "body", "word1"), 10u);
    std::size_t before = 0;
    for (const auto& n : fs::list_dir(dir))
        if (n[0] == '_') ++before;
    CHECK(before > 6);
    old.reset();  // last reference: the old segment files are deleted now
    std::size_t after = 0;
    for (const auto& n : fs::list_dir(dir))
        if (n[0] == '_') ++after;
    CHECK_EQ(after, 6u);
    CHECK(Index::check(dir).empty());
}
