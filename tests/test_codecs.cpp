#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "index/docvalues.h"
#include "index/postings.h"
#include "index/stored.h"
#include "index/termdict.h"
#include "testing.h"
#include "util/bitmap.h"
#include "util/bitpack.h"
#include "util/file.h"
#include "util/lz.h"

using namespace tarn;

TEST(codec, bitpack_all_widths) {
    testing::Rng rng(1);
    for (int bits = 0; bits <= 32; ++bits) {
        std::uint32_t in[128];
        std::uint64_t maxv = bits == 32 ? 0xFFFFFFFFull : ((1ull << bits) - 1);
        for (auto& v : in) v = static_cast<std::uint32_t>(rng() % (maxv + 1));
        if (bits > 0) in[7] = static_cast<std::uint32_t>(maxv);
        CHECK_EQ(bitpack::max_bits(in, 128), bits);
        ByteWriter w;
        bitpack::pack(in, bits, w);
        CHECK_EQ(w.size(), bitpack::packed_size(bits));
        std::uint32_t out[128];
        bitpack::unpack(reinterpret_cast<const unsigned char*>(w.data().data()), bits, out);
        CHECK(std::equal(in, in + 128, out));
    }
}

TEST(codec, packed_ints_random_access) {
    std::mt19937_64 rng(2);
    for (int bits : {0, 1, 3, 7, 13, 31, 33, 47, 64}) {
        std::vector<std::uint64_t> v(1000);
        for (auto& x : v) x = bits == 64 ? rng() : (bits == 0 ? 0 : rng() & ((1ull << bits) - 1));
        ByteWriter w;
        packed::write(v, bits, w);
        CHECK_EQ(w.size(), packed::bytes_for(v.size(), bits));
        const auto* p = reinterpret_cast<const unsigned char*>(w.data().data());
        for (std::size_t i = 0; i < v.size(); ++i)
            if (packed::get(p, bits, i) != v[i]) {
                CHECK_EQ(packed::get(p, bits, i), v[i]);
                break;
            }
    }
}

TEST(codec, lz_round_trips) {
    testing::Rng rng(3);
    std::vector<std::string> inputs = {"", "a", "abcd", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                                       std::string(100000, 'x')};
    std::string text;
    for (int i = 0; i < 2000; ++i) text += "the quick brown fox " + std::to_string(i % 37) + " ";
    inputs.push_back(text);
    std::string rnd(50000, '\0');
    for (auto& c : rnd) c = static_cast<char>(rng());
    inputs.push_back(rnd);
    std::string mixed;
    for (int i = 0; i < 300; ++i) mixed += (i % 3 ? std::string(i, 'q') : rnd.substr(static_cast<std::size_t>(i), 40));
    inputs.push_back(mixed);
    for (auto& in : inputs) {
        std::string c = lz::compress(in);
        CHECK_EQ(lz::decompress(c, in.size()), in);
    }
    CHECK(lz::compress(text).size() < text.size() / 5);
    CHECK(lz::compress(std::string(100000, 'x')).size() < 1000);
}

TEST(codec, lz_rejects_garbage) {
    std::string text;
    for (int i = 0; i < 500; ++i) text += "hello world ";
    std::string c = lz::compress(text);
    CHECK_THROWS(lz::decompress(c, text.size() + 1));
    CHECK_THROWS(lz::decompress(c.substr(0, c.size() / 2), text.size()));
    testing::Rng rng(4);
    int threw = 0;
    for (int t = 0; t < 200; ++t) {
        std::string bad = c;
        bad[rng() % bad.size()] = static_cast<char>(rng());
        try {
            std::string out = lz::decompress(bad, text.size());
            CHECK_EQ(out.size(), text.size());
        } catch (const CorruptionError&) {
            ++threw;
        }
    }
    CHECK(threw > 0);
}

TEST(codec, bitmap_round_trip) {
    Bitmap b(1000);
    CHECK(!b.any());
    CHECK(b.set(3));
    CHECK(!b.set(3));
    b.set(999);
    b.set(64);
    CHECK_EQ(b.count(), 3u);
    CHECK(b.test(64));
    CHECK(!b.test(65));
    CHECK(!b.test(5000));
    ByteWriter w;
    b.serialize(w);
    ByteReader r(w.data());
    Bitmap c = Bitmap::deserialize(r);
    CHECK(c == b);
    CHECK_EQ(c.count(), 3u);
    std::string bad = w.data();
    bad[4] = 9;  // wrong count
    ByteReader r2(bad);
    CHECK_THROWS(Bitmap::deserialize(r2));
}

TEST(codec, file_framing_detects_corruption) {
    std::string dir = testing::temp_dir("frame");
    std::string path = fs::join(dir, "x.bin");
    {
        fs::FileWriter w(path, "TEST");
        for (int i = 0; i < 10000; ++i) w.write("abcdefgh", 8);
        w.finish(true);
    }
    CHECK_EQ(fs::verify_file(path), std::string("TEST"));
    fs::IndexFile f(path, "TEST", true);
    CHECK_EQ(f.body().size(), 80000u);
    CHECK_THROWS(fs::IndexFile(path, "OTHR", false));
    std::string data = fs::read_file(path);
    data[5000] ^= 1;
    fs::write_atomic(path, data);
    CHECK_THROWS(fs::verify_file(path));
    fs::IndexFile lazy(path, "TEST", false);  // structure is fine
    CHECK_THROWS(lazy.verify());
    fs::write_atomic(path, data.substr(0, data.size() - 3));
    CHECK_THROWS(fs::verify_file(path));
    std::string framed = fs::frame("ABCD", "payload");
    CHECK_EQ(std::string(fs::unframe(framed, "ABCD", "mem")), std::string("payload"));
    framed[13] ^= 4;
    CHECK_THROWS(fs::unframe(framed, "ABCD", "mem"));
}

namespace {

struct TermPostings {
    std::vector<DocId> docs;
    std::vector<std::uint32_t> freqs;
    std::vector<std::uint32_t> positions;
};

TermPostings random_postings(testing::Rng& rng, std::size_t n, std::uint32_t universe) {
    std::set<DocId> s;
    while (s.size() < n) s.insert(rng() % universe);
    TermPostings p;
    p.docs.assign(s.begin(), s.end());
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t f = (rng() % 4 == 0) ? 1 + rng() % 20 : 1;
        p.freqs.push_back(f);
        std::set<std::uint32_t> ps;
        while (ps.size() < f) ps.insert(rng() % 500);
        p.positions.insert(p.positions.end(), ps.begin(), ps.end());
    }
    return p;
}

}  // namespace

TEST(codec, postings_round_trip_and_skipping) {
    std::string dir = testing::temp_dir("postings");
    testing::Rng rng(5);
    std::vector<std::size_t> sizes = {1, 2, 127, 128, 129, 255, 256, 257, 1000, 5000};
    std::vector<TermPostings> lists;
    std::vector<TermMeta> metas;
    const std::uint32_t universe = 20000;
    std::vector<std::uint64_t> lens(universe);
    for (auto& l : lens) l = 1 + rng() % 300;
    ByteWriter nb;
    packed::write(lens, 9, nb);
    NormsView norms{reinterpret_cast<const unsigned char*>(nb.data().data()), 9, universe};
    {
        fs::FileWriter pst(fs::join(dir, "t.pst"), "PST");
        fs::FileWriter pos(fs::join(dir, "t.pos"), "POS");
        PostingsWriter pw(pst, &pos);
        for (auto n : sizes) {
            lists.push_back(random_postings(rng, n, universe));
            auto& l = lists.back();
            metas.push_back(pw.add(l.docs.data(), l.freqs.data(), n, l.positions.data(), norms));
        }
        pst.finish(false);
        pos.finish(false);
    }
    fs::IndexFile pst(fs::join(dir, "t.pst"), "PST", true);
    fs::IndexFile pos(fs::join(dir, "t.pos"), "POS", true);
    const unsigned char* pbase = pst.body_ptr() - fs::kHeaderSize;
    std::size_t psize = pst.file_size() - fs::kFooterSize;
    const unsigned char* qbase = pos.body_ptr() - fs::kHeaderSize;
    std::size_t qsize = pos.file_size() - fs::kFooterSize;
    for (std::size_t t = 0; t < lists.size(); ++t) {
        auto& l = lists[t];
        CHECK_EQ(metas[t].df, static_cast<std::uint32_t>(l.docs.size()));
        // Full iteration with positions.
        PostingsIterator it(pbase, psize, qbase, qsize, metas[t], true, norms);
        std::size_t pi = 0;
        bool ok = true;
        std::uint32_t max_tf = 0;
        for (std::size_t i = 0; i < l.docs.size(); ++i) {
            DocId d = it.next();
            if (d != l.docs[i] || it.freq() != l.freqs[i]) ok = false;
            max_tf = std::max(max_tf, l.freqs[i]);
            if (i % 3 == 0) {
                auto& ps = it.positions();
                for (std::size_t k = 0; k < ps.size(); ++k)
                    if (ps[k] != l.positions[pi + k]) ok = false;
            }
            pi += l.freqs[i];
        }
        CHECK(ok);
        CHECK_EQ(it.next(), kNoMoreDocs);
        CHECK_EQ(it.term_max_tf(), max_tf);
        // Random advances compared against lower_bound.
        PostingsIterator a(pbase, psize, qbase, qsize, metas[t], true, norms);
        DocId target = 0;
        while (true) {
            target += 1 + rng() % 400;
            DocId got = a.advance(target);
            auto lb = std::lower_bound(l.docs.begin(), l.docs.end(), target);
            DocId want = lb == l.docs.end() ? kNoMoreDocs : *lb;
            if (got != want) {
                CHECK_EQ(got, want);
                break;
            }
            if (got == kNoMoreDocs) break;
            if (got >= target) target = got;
            if (rng() % 5 == 0) {
                // positions after advance must match too
                std::size_t idx = static_cast<std::size_t>(lb - l.docs.begin());
                std::size_t off = 0;
                for (std::size_t k = 0; k < idx; ++k) off += l.freqs[k];
                auto& ps = a.positions();
                CHECK_EQ(ps.size(), static_cast<std::size_t>(l.freqs[idx]));
                if (!ps.empty()) CHECK_EQ(ps[0], l.positions[off]);
            }
        }
        // Block impacts are upper bounds for every doc in the block.
        PostingsIterator b(pbase, psize, qbase, qsize, metas[t], false, norms);
        for (std::size_t i = 0; i < l.docs.size(); ++i) {
            b.shallow_advance(l.docs[i]);
            CHECK(b.block_last_doc() >= l.docs[i]);
            if (b.block_max_tf() < l.freqs[i] || b.block_min_len() > lens[l.docs[i]]) {
                CHECK(false);
                break;
            }
        }
        b.shallow_advance(kNoMoreDocs - 1);
        CHECK_EQ(b.block_last_doc(), l.docs.back() >= kNoMoreDocs - 1 ? l.docs.back() : kNoMoreDocs);
    }
}

TEST(codec, termdict_lookup_and_enum) {
    std::string dir = testing::temp_dir("termdict");
    testing::Rng rng(6);
    std::map<std::uint32_t, std::map<std::string, TermMeta>> want;
    for (std::uint32_t f : {1u, 4u, 9u}) {
        for (int i = 0; i < (f == 4 ? 5 : 1000); ++i) {
            std::string t;
            int len = 1 + static_cast<int>(rng() % 12);
            for (int k = 0; k < len; ++k) t.push_back(static_cast<char>('a' + rng() % 6));
            TermMeta m;
            m.df = 1 + rng() % 100;
            m.ttf = m.df + rng() % 50;
            want[f][t] = m;
        }
        std::uint64_t off = 100;
        for (auto& [t, m] : want[f]) {
            off += rng() % 1000;
            m.pst_offset = off;
            m.pos_offset = off * 2;
        }
    }
    {
        fs::FileWriter w(fs::join(dir, "t.tim"), "TIM");
        TermDictWriter tw(w);
        for (auto& [f, terms] : want) {
            tw.begin_field(f);
            for (auto& [t, m] : terms) tw.add(t, m);
            tw.end_field(static_cast<std::uint32_t>(terms.size()), 12345);
        }
        tw.finish();
        w.finish(false);
    }
    fs::IndexFile file(fs::join(dir, "t.tim"), "TIM", true);
    TermDictReader r(file.body());
    r.verify();
    for (auto& [f, terms] : want) {
        REQUIRE(r.stats(f) != nullptr);
        CHECK_EQ(r.stats(f)->term_count, terms.size());
        CHECK_EQ(r.stats(f)->sum_ttf, 12345u);
        bool ok = true;
        for (auto& [t, m] : terms) {
            auto got = r.lookup(f, t);
            if (!got || got->df != m.df || got->ttf != m.ttf || got->pst_offset != m.pst_offset ||
                got->pos_offset != m.pos_offset)
                ok = false;
        }
        CHECK(ok);
        CHECK(!r.lookup(f, "zzzz").has_value());
        CHECK(!r.lookup(f, "").has_value());
        // Enumerate in order.
        auto e = r.terms(f);
        REQUIRE(e != nullptr);
        std::vector<std::string> seen;
        for (bool v = e->first(); v; v = e->next()) seen.push_back(e->term());
        std::vector<std::string> keys;
        for (auto& kv : terms) keys.push_back(kv.first);
        CHECK(seen == keys);
        // seek_ceil against std::map::lower_bound.
        for (int i = 0; i < 300; ++i) {
            std::string probe;
            int len = static_cast<int>(rng() % 6);
            for (int k = 0; k < len; ++k) probe.push_back(static_cast<char>('a' + rng() % 7));
            auto lb = terms.lower_bound(probe);
            bool v = e->seek_ceil(probe);
            if (lb == terms.end()) {
                CHECK(!v);
            } else {
                REQUIRE(v);
                CHECK_EQ(e->term(), lb->first);
            }
        }
    }
    CHECK(r.stats(2) == nullptr);
    CHECK(r.terms(2) == nullptr);
    CHECK(!r.lookup(2, "a").has_value());
}

TEST(codec, stored_fields_round_trip) {
    std::string dir = testing::temp_dir("stored");
    testing::Rng rng(7);
    std::vector<std::string> docs;
    for (int i = 0; i < 3000; ++i) {
        std::string d = "{\"id\":\"" + std::to_string(i) + "\",\"body\":\"";
        int words = static_cast<int>(rng() % 60);
        for (int k = 0; k < words; ++k) d += "word" + std::to_string(rng() % 100) + " ";
        d += "\"}";
        if (i == 17) d = "";
        docs.push_back(d);
    }
    {
        fs::FileWriter w(fs::join(dir, "s.sto"), "STO");
        StoredWriter sw(w);
        for (auto& d : docs) sw.add(d);
        sw.finish();
        w.finish(false);
    }
    fs::IndexFile f(fs::join(dir, "s.sto"), "STO", true);
    StoredReader r(f.body_ptr() - fs::kHeaderSize, f.file_size() - fs::kFooterSize);
    r.verify();
    CHECK_EQ(r.count(), 3000u);
    bool ok = true;
    for (int i = 0; i < 3000; i += 7)
        if (r.get(static_cast<DocId>(i)) != docs[static_cast<std::size_t>(i)]) ok = false;
    for (int i = 2999; i >= 0; i -= 13)
        if (r.get(static_cast<DocId>(i)) != docs[static_cast<std::size_t>(i)]) ok = false;
    CHECK(ok);
    CHECK_THROWS(r.get(3000));
    CHECK(f.file_size() < 3000 * 200);
}

TEST(codec, doc_values_round_trip) {
    std::string dir = testing::temp_dir("dv");
    std::vector<DocValuesColumn> cols(3);
    cols[0].field = 2;
    cols[0].type = DocValuesType::Keyword;
    cols[1].field = 5;
    cols[1].type = DocValuesType::Numeric;
    cols[2].field = 6;
    cols[2].type = DocValuesType::Keyword;  // all missing
    const std::uint32_t n = 500;
    for (std::uint32_t d = 0; d < n; ++d) {
        if (d % 7 == 0)
            cols[0].keywords.push_back(std::nullopt);
        else
            cols[0].keywords.push_back("cat" + std::to_string(d % 13));
        if (d % 5 == 0)
            cols[1].numbers.push_back(std::nullopt);
        else
            cols[1].numbers.push_back(d * 1.5 - 100);
        cols[2].keywords.push_back(std::nullopt);
    }
    {
        fs::FileWriter w(fs::join(dir, "d.dvs"), "DVS");
        write_doc_values(w, n, cols);
        w.finish(false);
    }
    fs::IndexFile f(fs::join(dir, "d.dvs"), "DVS", true);
    DocValuesReader r(f.body_ptr() - fs::kHeaderSize, f.file_size() - fs::kFooterSize);
    r.verify();
    const KeywordValues* kw = r.keyword(2);
    REQUIRE(kw != nullptr);
    CHECK_EQ(kw->value_count(), 13u);
    bool ok = true;
    for (std::uint32_t d = 0; d < n; ++d) {
        auto o = kw->ord(d);
        if (d % 7 == 0) {
            if (o != -1) ok = false;
        } else if (o < 0 || kw->value(static_cast<std::uint32_t>(o)) != "cat" + std::to_string(d % 13)) {
            ok = false;
        }
    }
    CHECK(ok);
    CHECK_EQ(kw->find("cat3"), kw->find("cat3"));
    CHECK(kw->find("cat3") >= 0);
    CHECK_EQ(kw->find("dog"), -1);
    const NumericValues* nv = r.numeric(5);
    REQUIRE(nv != nullptr);
    CHECK(!nv->has(0));
    CHECK(nv->has(1));
    CHECK_EQ(nv->get(3), 3 * 1.5 - 100);
    CHECK(r.numeric(2) == nullptr);
    CHECK(r.keyword(5) == nullptr);
    CHECK_EQ(r.keyword(6)->value_count(), 0u);
    CHECK_EQ(r.keyword(6)->ord(10), -1);
}
