#include <algorithm>
#include <cmath>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "index/index.h"
#include "reference.h"
#include "search/levenshtein.h"
#include "search/query_parser.h"
#include "search/searcher.h"
#include "testing.h"

using namespace tarn;

namespace {

IndexOptions opts(const char* schema) {
    IndexOptions o;
    o.background_merges = false;
    o.schema = json::parse(schema);
    return o;
}

const char* kSchema = R"({"fields":{
    "title":{"type":"text","analyzer":"standard"},
    "body":{"type":"text","analyzer":"english"},
    "tag":{"type":"keyword"},
    "price":{"type":"numeric"}},
  "default_fields":["title","body"]})";

std::string parsed(const Schema& s, const std::string& q) {
    return QueryParser(s).parse(q)->to_string(s);
}

std::map<std::string, double> by_id(Searcher& s, const QueryPtr& q) {
    std::map<std::string, double> out;
    for (auto& [doc, score] : s.all_matches(q)) out[json::parse(s.snapshot().stored(doc)).get_string("id")] = score;
    return out;
}

}  // namespace

// ------------------------------------------------------------ query parser

TEST(parser, terms_fields_and_operators) {
    Schema s = Schema::from_json(json::parse(kSchema));
    CHECK_EQ(parsed(s, "fox"), std::string("(title:fox body:fox)"));
    CHECK_EQ(parsed(s, "title:fox"), std::string("title:fox"));
    CHECK_EQ(parsed(s, "title:fox body:dogs"), std::string("(title:fox body:dog)"));
    CHECK_EQ(parsed(s, "title:a AND title:b"), std::string("(+title:a +title:b)"));
    CHECK_EQ(parsed(s, "title:a && title:b || title:c"), std::string("((+title:a +title:b) title:c)"));
    CHECK_EQ(parsed(s, "title:a OR title:b AND title:c"), std::string("(title:a (+title:b +title:c))"));
    CHECK_EQ(parsed(s, "+title:a -title:b title:c"), std::string("(+title:a -title:b title:c)"));
    CHECK_EQ(parsed(s, "title:a NOT title:b"), std::string("(title:a -title:b)"));
    CHECK_EQ(parsed(s, "NOT title:b"), std::string("(+*:* -title:b)"));
    CHECK_EQ(parsed(s, "title:(a OR b) AND tag:x"), std::string("(+(title:a title:b) +tag:x)"));
    CHECK_EQ(parsed(s, "(title:a)"), std::string("title:a"));
}

TEST(parser, phrases_prefix_fuzzy_boost) {
    Schema s = Schema::from_json(json::parse(kSchema));
    CHECK_EQ(parsed(s, "title:\"quick brown fox\""), std::string("title:\"quick brown fox\""));
    CHECK_EQ(parsed(s, "title:\"quick fox\"~2"), std::string("title:\"quick fox\"~2"));
    CHECK_EQ(parsed(s, "title:quick-brown"), std::string("title:\"quick brown\""));
    CHECK_EQ(parsed(s, "title:Qui*"), std::string("title:qui*"));
    CHECK_EQ(parsed(s, "title:roam~1"), std::string("title:roam~1"));
    CHECK_EQ(parsed(s, "title:roam~"), std::string("title:roam~2"));
    CHECK_EQ(parsed(s, "title:roam~0"), std::string("title:roam"));
    CHECK_EQ(parsed(s, "title:fox^2.5"), std::string("title:fox^2.5"));
    CHECK_EQ(parsed(s, "(title:a title:b)^2"), std::string("(title:a title:b)^2"));
    CHECK_EQ(parsed(s, "body:\"the running dogs\""), std::string("body:\"run dog\""));
    // Phrase keeps the gap left by the removed stop word.
    auto q = QueryParser(s).parse("body:\"dogs and cats\"");
    REQUIRE(q->kind == Query::Kind::Phrase);
    CHECK_EQ(q->positions[1], 2u);
}

TEST(parser, ranges_and_keywords) {
    Schema s = Schema::from_json(json::parse(kSchema));
    CHECK_EQ(parsed(s, "price:[10 TO 20]"), std::string("price:[10 TO 20]"));
    CHECK_EQ(parsed(s, "price:{10 TO *]"), std::string("price:{10 TO *]"));
    CHECK_EQ(parsed(s, "price:[-5 TO 2.5}"), std::string("price:[-5 TO 2.5}"));
    CHECK_EQ(parsed(s, "price:7"), std::string("price:[7 TO 7]"));
    CHECK_EQ(parsed(s, "tag:[a TO m]"), std::string("tag:[a TO m]"));
    CHECK_EQ(parsed(s, "tag:New-York"), std::string("tag:New-York"));
    CHECK_EQ(parsed(s, "tag:\"New York\""), std::string("tag:New York"));
    CHECK_EQ(parsed(s, "*"), std::string("*:*"));
    CHECK_EQ(parsed(s, "*:*"), std::string("*:*"));
}

TEST(parser, stop_words_and_empty) {
    Schema s = Schema::from_json(json::parse(kSchema));
    CHECK_EQ(parsed(s, "body:the"), std::string("<none>"));
    CHECK_EQ(parsed(s, ""), std::string("<none>"));
    CHECK_EQ(parsed(s, "body:the body:fox"), std::string("body:fox"));
    CHECK_EQ(parsed(s, "+body:the +body:fox"), std::string("<none>"));
    CHECK_EQ(parsed(s, "body:fox -body:the"), std::string("body:fox"));
}

TEST(parser, escapes_and_unicode) {
    Schema s = Schema::from_json(json::parse(kSchema));
    CHECK_EQ(parsed(s, "tag:a\\:b"), std::string("tag:a:b"));
    CHECK_EQ(parsed(s, "tag:\"say \\\"hi\\\"\""), std::string("tag:say \"hi\""));
    CHECK_EQ(parsed(s, "tag:x\\*"), std::string("tag:x*"));  // escaped star is not a prefix query
    CHECK(QueryParser(s).parse("tag:x\\*")->kind == Query::Kind::Term);
    CHECK_EQ(parsed(s, "title:Caf\xC3\xA9"), std::string("title:cafe"));
    CHECK_EQ(parsed(s, "title:\xCE\xA3\xCE\x9F\xCE\xA6\xCE\x9F\xCE\xA3"),
             std::string("title:\xCF\x83\xCE\xBF\xCF\x86\xCE\xBF\xCF\x83"));
    CHECK_EQ(parsed(s, "title:\xE4\xB8\xAD\xE6\x96\x87"), std::string("title:\"\xE4\xB8\xAD \xE6\x96\x87\""));
}

TEST(parser, errors) {
    Schema s = Schema::from_json(json::parse(kSchema));
    QueryParser p(s);
    const char* bad[] = {"(a",    "a)", "\"open", "nofield:x", "price:[1 TO]", "price:[a TO b]", "title:[a TO b]",
                         "a AND", "OR", "NOT",    "price:abc", "a^",           "price:x*",       "title:a^-1"};
    for (const char* b : bad) CHECK_THROWS(p.parse(b));
    try {
        p.parse("title:x AND (y");
        CHECK(false);
    } catch (const QueryParseError& e) {
        CHECK(e.pos() > 0);
    }
}

// ----------------------------------------------------------------- scoring

TEST(scoring, bm25_matches_hand_computed_values) {
    std::string dir = testing::temp_dir("bm25");
    auto idx = Index::open(dir, opts(R"({"fields":{"body":{"type":"text","analyzer":"standard"}}})"));
    idx->add(json::parse(R"({"id":"0","body":"a b c"})"));
    idx->add(json::parse(R"({"id":"1","body":"a a d e"})"));
    idx->add(json::parse(R"({"id":"2","body":"b"})"));
    idx->refresh();
    Searcher s(idx->snapshot());
    // idf(a) = ln(1 + (3 - 2 + 0.5) / (2 + 0.5)), avgdl = 8/3, k1 = 1.2, b = 0.75
    auto a = by_id(s, s.parse("body:a"));
    CHECK_EQ(a.size(), 2u);
    CHECK_NEAR(a["0"], 0.4471385878229701, 1e-12);
    CHECK_NEAR(a["1"], 0.5665797174469143, 1e-12);
    auto ph = by_id(s, s.parse("body:\"a d\""));
    CHECK_EQ(ph.size(), 1u);
    CHECK_NEAR(ph["1"], 1.2044650343269496, 1e-12);
    auto bo = by_id(s, s.parse("body:b OR body:e"));
    CHECK_NEAR(bo["0"], 0.4471385878229701, 1e-12);
    CHECK_NEAR(bo["1"], 0.8142733421229428, 1e-12);
    CHECK_NEAR(bo["2"], 0.6314552576125915, 1e-12);
    auto boost = by_id(s, s.parse("body:c^2"));
    CHECK_NEAR(boost["0"], 1.8662264705952847, 1e-12);
    // Scores are the same when the documents are split over segments.
    idx->add(json::parse(R"({"id":"2","body":"b"})"));  // replace: same content, new segment
    idx->refresh();
    idx->force_merge(1);
    idx->refresh();
    Searcher s2(idx->snapshot());
    CHECK_NEAR(by_id(s2, s2.parse("body:a"))["1"], 0.5665797174469143, 1e-12);
}

TEST(scoring, ranking_order_and_ties) {
    std::string dir = testing::temp_dir("rank");
    auto idx = Index::open(dir, opts(R"({"fields":{"body":{"type":"text"}}})"));
    idx->add(json::parse(R"({"id":"long","body":"fox and many other words in this longer document"})"));
    idx->add(json::parse(R"({"id":"short","body":"fox"})"));
    idx->add(json::parse(R"({"id":"twice","body":"fox fox jumps"})"));
    idx->add(json::parse(R"({"id":"tie","body":"fox"})"));
    idx->refresh();
    Searcher s(idx->snapshot());
    SearchRequest r;
    r.query = "body:fox";
    auto res = s.search(r);
    REQUIRE_EQ(res.hits.size(), 4u);
    CHECK_EQ(res.hits[0].id, std::string("twice"));
    CHECK_EQ(res.hits[1].id, std::string("short"));  // tie broken by doc id
    CHECK_EQ(res.hits[2].id, std::string("tie"));
    CHECK_EQ(res.hits[3].id, std::string("long"));
    r.k = 2;
    r.offset = 1;
    res = s.search(r);
    REQUIRE_EQ(res.hits.size(), 2u);
    CHECK_EQ(res.hits[0].id, std::string("short"));
}

// ----------------------------------------------------------------- features

TEST(search, sort_facets_filter_highlight) {
    std::string dir = testing::temp_dir("features");
    auto idx = Index::open(dir, opts(kSchema));
    idx->add(json::parse(
        R"({"id":"1","title":"Red apple","body":"A crisp red apple from the north","tag":"fruit","price":3})"));
    idx->add(json::parse(R"({"id":"2","title":"Green apple","body":"Green apples are sour","tag":"fruit","price":2})"));
    idx->add(json::parse(
        R"({"id":"3","title":"Apple pie","body":"Bake the apple pie for an hour","tag":"dessert","price":8})"));
    idx->add(json::parse(R"({"id":"4","title":"Carrot","body":"Carrots are orange","tag":"vegetable"})"));
    idx->refresh();
    Searcher s(idx->snapshot());

    SearchRequest r;
    r.query = "apple";
    r.sort = {{"price", true}};
    r.facets = {{"tag", 10}};
    auto res = s.search(r);
    CHECK_EQ(res.total, 3u);
    CHECK(res.total_exact);
    REQUIRE_EQ(res.hits.size(), 3u);
    CHECK_EQ(res.hits[0].id, std::string("3"));
    CHECK_EQ(res.hits[2].id, std::string("2"));
    CHECK_EQ(res.hits[0].sort_values[0].as_double(), 8.0);
    REQUIRE_EQ(res.facets.size(), 1u);
    REQUIRE_EQ(res.facets[0].values.size(), 2u);
    CHECK_EQ(res.facets[0].values[0].first, std::string("fruit"));
    CHECK_EQ(res.facets[0].values[0].second, 2u);

    // Missing sort values go last in both directions.
    SearchRequest all;
    all.query = "*";
    all.sort = {{"price", false}};
    res = s.search(all);
    REQUIRE_EQ(res.hits.size(), 4u);
    CHECK_EQ(res.hits[0].id, std::string("2"));
    CHECK_EQ(res.hits[3].id, std::string("4"));
    CHECK(res.hits[3].sort_values[0].is_null());
    all.sort = {{"tag", true}, {"price", false}};
    res = s.search(all);
    CHECK_EQ(res.hits[0].id, std::string("4"));
    CHECK_EQ(res.hits[1].id, std::string("2"));

    SearchRequest f;
    f.query = "apple";
    f.filter = "price:[* TO 5]";
    res = s.search(f);
    CHECK_EQ(res.total, 2u);

    SearchRequest h;
    h.query = "body:apple";
    h.highlight = {"body"};
    res = s.search(h);
    REQUIRE(!res.hits.empty());
    bool found = false;
    for (const auto& hit : res.hits) {
        if (hit.id != "1") continue;
        found = true;
        REQUIRE_EQ(hit.highlights.size(), 1u);
        const Highlight& hl = hit.highlights[0].second;
        CHECK_EQ(hl.snippet, std::string("A crisp red <em>apple</em> from the north"));
        REQUIRE_EQ(hl.offsets.size(), 1u);
        CHECK_EQ(hl.offsets[0].first, 12u);
        CHECK_EQ(hl.offsets[0].second, 17u);
    }
    CHECK(found);
    CHECK_THROWS(s.search([] {
        SearchRequest x;
        x.query = "a";
        x.sort = {{"body", false}};
        return x;
    }()));
}

TEST(search, highlight_long_text_picks_window) {
    Analyzer a(Analyzer::named("english"));
    std::string text;
    for (int i = 0; i < 40; ++i) text += "filler words here ";
    text += "the quick brown fox jumps ";
    for (int i = 0; i < 40; ++i) text += "more filler text ";
    HighlightTerms t;
    t.exact = {"fox", "quick"};
    Highlight h = highlight(text, a, t, 60);
    CHECK(h.snippet.find("<em>quick</em> brown <em>fox</em>") != std::string::npos);
    CHECK(h.snippet.size() < 120);
    CHECK_EQ(h.offsets.size(), 2u);
    HighlightTerms p;
    p.prefixes = {"jum"};
    CHECK(highlight(text, a, p, 60).snippet.find("<em>jumps</em>") != std::string::npos);
}

TEST(search, keyword_range_and_prefix) {
    std::string dir = testing::temp_dir("kwrange");
    auto idx = Index::open(dir, opts(kSchema));
    const char* tags[] = {"apple", "banana", "cherry", "date", "elder"};
    for (int i = 0; i < 5; ++i) {
        json::Value d = json::Value::object();
        d.set("id", std::to_string(i));
        d.set("tag", tags[i]);
        idx->add(d);
    }
    idx->refresh();
    Searcher s(idx->snapshot());
    CHECK_EQ(s.count(s.parse("tag:[banana TO date]")), 3u);
    CHECK_EQ(s.count(s.parse("tag:{banana TO date}")), 1u);
    CHECK_EQ(s.count(s.parse("tag:{banana TO dz]")), 2u);
    CHECK_EQ(s.count(s.parse("tag:[* TO c]")), 2u);
    CHECK_EQ(s.count(s.parse("tag:b*")), 1u);
    CHECK_EQ(s.count(s.parse("tag:*")), 5u);
}

TEST(search, levenshtein_automaton_matches_dp) {
    testing::Rng rng(21);
    const char* alpha = "abcde";
    for (int t = 0; t < 300; ++t) {
        std::string w, x;
        for (int i = 0, n = static_cast<int>(rng() % 7); i < n; ++i) w.push_back(alpha[rng() % 5]);
        for (int i = 0, n = static_cast<int>(rng() % 8); i < n; ++i) x.push_back(alpha[rng() % 5]);
        for (int k = 1; k <= 2; ++k) {
            LevenshteinAutomaton la(w, k);
            int d = edit_distance(w, x);
            int got = la.distance(x);
            if ((d <= k ? d : -1) != got) {
                CHECK_EQ(w + "/" + x + " " + std::to_string(got), w + "/" + x + " " + std::to_string(d));
                return;
            }
        }
    }
    LevenshteinAutomaton u("\xC3\xA9t\xC3\xA9", 1);  // été
    CHECK_EQ(u.distance("ete"), -1);
    CHECK_EQ(u.distance("\xC3\xA9te"), 1);
    CHECK_EQ(edit_distance("kitten", "sitting"), 3);
}

TEST(search, fuzzy_and_wand_agree_with_exhaustive) {
    std::string dir = testing::temp_dir("wand");
    IndexOptions o = opts(R"({"fields":{"body":{"type":"text"}}})");
    o.max_buffered_docs = 700;
    auto idx = Index::open(dir, o);
    testing::Rng rng(22);
    std::vector<std::string> vocab;
    for (int i = 0; i < 300; ++i) vocab.push_back("w" + std::to_string(i));
    for (int d = 0; d < 3000; ++d) {
        std::string body;
        int len = 3 + static_cast<int>(rng() % 30);
        for (int i = 0; i < len; ++i) {
            // Rough Zipf: small indexes are much more frequent.
            double u = std::uniform_real_distribution<double>(0, 1)(rng);
            int k = static_cast<int>(std::pow(300.0, u)) - 1;
            body += vocab[static_cast<std::size_t>(std::clamp(k, 0, 299))] + " ";
        }
        json::Value v = json::Value::object();
        v.set("id", std::to_string(d));
        v.set("body", body);
        idx->add(v);
    }
    idx->refresh();
    CHECK(idx->stats().segments.size() >= 4);
    Searcher s(idx->snapshot());
    const char* queries[] = {"w0 w5", "w1 w17 w250", "w3", "w100 w101 w102 w103", "\"w0 w1\" w2", "w12~1 w4"};
    for (const char* qs : queries) {
        SearchRequest r;
        r.query = std::string("body:(") + qs + ")";
        r.k = 10;
        auto wand = s.search(r);
        r.exact_total = true;
        auto full = s.search(r);
        CHECK(full.total_exact);
        CHECK(!wand.total_exact);
        CHECK(wand.total <= full.total);
        REQUIRE_EQ(wand.hits.size(), full.hits.size());
        for (std::size_t i = 0; i < wand.hits.size(); ++i) {
            CHECK_NEAR(wand.hits[i].score, full.hits[i].score, 1e-9);
            CHECK_EQ(wand.hits[i].doc, full.hits[i].doc);
        }
    }
    // Fuzzy expands to nearby terms only.
    auto fz = s.rewrite(s.parse("body:w12~1"));
    REQUIRE(fz->kind == Query::Kind::Bool);
    for (const auto& c : fz->clauses) CHECK(edit_distance(c.query->term, "w12") <= 1);
}

// ----------------------------------------------------------- model testing

namespace {

const char* kWords[] = {"run",    "running",     "runs",  "fox",    "foxes",  "brown", "quick", "jump",
                        "jumped", "lazy",        "dog",   "dogs",   "the",    "a",     "of",    "and",
                        "cafe",   "caf\xC3\xA9", "river", "stone",  "stones", "tarn",  "lake",  "hill",
                        "mist",   "night",       "light", "lights", "bird"};
const char* kTags[] = {"red", "green", "blue", "black", "white"};

std::string random_text(testing::Rng& rng, int min_words, int max_words) {
    std::string s;
    int n = min_words + static_cast<int>(rng() % static_cast<unsigned>(max_words - min_words + 1));
    for (int i = 0; i < n; ++i) {
        if (i) s += " ";
        s += kWords[rng() % (sizeof kWords / sizeof kWords[0])];
    }
    return s;
}

json::Value random_doc(testing::Rng& rng, const std::string& id) {
    json::Value d = json::Value::object();
    d.set("id", id);
    if (rng() % 10) d.set("title", random_text(rng, 1, 4));
    if (rng() % 10) d.set("body", random_text(rng, 0, 25));
    if (rng() % 4) d.set("tag", kTags[rng() % 5]);
    if (rng() % 3) d.set("price", static_cast<double>(rng() % 100) / 4.0);
    return d;
}

std::string random_word(testing::Rng& rng) {
    return kWords[rng() % (sizeof kWords / sizeof kWords[0])];
}

std::string random_leaf(testing::Rng& rng) {
    const char* tfields[] = {"title:", "body:", ""};
    std::string f = tfields[rng() % 3];
    switch (rng() % 10) {
        case 0:
            return f + "\"" + random_word(rng) + " " + random_word(rng) + "\"";
        case 1:
            return f + "\"" + random_word(rng) + " " + random_word(rng) + "\"~" + std::to_string(rng() % 3);
        case 2:
            return f + random_word(rng).substr(0, 1 + rng() % 3) + "*";
        case 3:
            return f + random_word(rng) + "~" + std::to_string(1 + rng() % 2);
        case 4: {
            int lo = static_cast<int>(rng() % 20);
            return "price:[" + std::to_string(lo) + " TO " + std::to_string(lo + static_cast<int>(rng() % 10)) +
                   (rng() % 2 ? "]" : "}");
        }
        case 5:
            return std::string("tag:") + kTags[rng() % 5];
        case 6:
            return f + random_word(rng) + "^" + std::to_string(1 + rng() % 3);
        default:
            return f + random_word(rng);
    }
}

std::string random_query(testing::Rng& rng, int depth = 0) {
    if (depth > 2 || rng() % 3 == 0) return random_leaf(rng);
    std::string a = random_query(rng, depth + 1);
    std::string b = random_query(rng, depth + 1);
    switch (rng() % 7) {
        case 0:
            return a + " AND " + b;
        case 1:
            return a + " OR " + b;
        case 2:
            return a + " NOT " + b;
        case 3:
            return "+(" + a + ") " + b;
        case 4:
            return "(" + a + " " + b + ")";
        case 5:
            return a + " -(" + b + ")";
        default:
            return a + " " + b;
    }
}

}  // namespace

TEST(model, random_queries_match_brute_force_reference) {
    std::string dir = testing::temp_dir("model");
    IndexOptions o = opts(kSchema);
    o.max_buffered_docs = 37;
    auto idx = Index::open(dir, o);
    testing::Rng rng(23);
    std::map<std::string, json::Value> live;
    for (int i = 0; i < 400; ++i) {
        std::string id = std::to_string(rng() % 300);
        if (rng() % 8 == 0) {
            idx->remove(id);
            live.erase(id);
            continue;
        }
        json::Value d = random_doc(rng, id);
        idx->add(d);
        live[id] = d;
        if (rng() % 50 == 0) idx->refresh();
    }
    idx->refresh();
    REQUIRE(idx->stats().segments.size() > 3);
    REQUIRE(idx->stats().deleted > 0);

    auto check_phase = [&](bool scores) {
        auto snap = idx->snapshot();
        Searcher s(snap);
        reference::Model model(snap->schema());
        model.set_docs(live);
        int compared = 0;
        int nonempty = 0;
        for (int t = 0; t < 700; ++t) {
            std::string qs = random_query(rng);
            QueryPtr q;
            try {
                q = s.parse(qs);
            } catch (const Error& e) {
                CHECK_EQ(qs + ": " + e.what(), std::string(""));
                continue;
            }
            auto want = model.evaluate(q);
            auto got = by_id(s, q);
            ++compared;
            if (!want.empty()) ++nonempty;
            std::set<std::string> wk, gk;
            for (auto& kv : want) wk.insert(kv.first);
            for (auto& kv : got) gk.insert(kv.first);
            if (wk != gk) {
                CHECK_EQ(qs + " -> " + q->to_string(snap->schema()) + " matched " + std::to_string(gk.size()),
                         qs + " -> " + q->to_string(snap->schema()) + " matched " + std::to_string(wk.size()));
                continue;
            }
            if (!scores) continue;
            for (auto& [id, sc] : want)
                if (std::fabs(got[id] - sc) > 1e-9 * std::max(1.0, sc)) {
                    CHECK_EQ(qs + " doc " + id + " score " + std::to_string(got[id]),
                             qs + " doc " + id + " score " + std::to_string(sc));
                    break;
                }
            // Top-k through the full search path (WAND where it applies).
            SearchRequest r;
            r.parsed = q;
            r.k = 5;
            auto res = s.search(r);
            std::vector<double> ref_scores;
            for (auto& kv : want) ref_scores.push_back(kv.second);
            std::sort(ref_scores.rbegin(), ref_scores.rend());
            REQUIRE_EQ(res.hits.size(), std::min<std::size_t>(5, ref_scores.size()));
            for (std::size_t i = 0; i < res.hits.size(); ++i) {
                CHECK_NEAR(res.hits[i].score, ref_scores[i], 1e-9 * std::max(1.0, ref_scores[i]));
                CHECK_NEAR(res.hits[i].score, want[res.hits[i].id], 1e-9 * std::max(1.0, ref_scores[i]));
            }
            if (res.total_exact) CHECK_EQ(res.total, want.size());
        }
        CHECK(compared > 650);
        CHECK(nonempty > 250);
    };
    // With deletes and many segments, match sets must agree. Scores use
    // statistics that still count deleted documents, so compare them
    // after merging away the deletes.
    check_phase(false);
    idx->force_merge(1);
    idx->refresh();
    CHECK_EQ(idx->stats().deleted, 0u);
    check_phase(true);
}
