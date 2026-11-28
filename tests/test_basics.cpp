#include <cstdint>
#include <string>

#include "testing.h"
#include "util/bytes.h"
#include "util/crc32.h"
#include "util/json.h"
#include "util/utf8.h"

using namespace tarn;

TEST(utf8, round_trip_all_planes) {
    for (char32_t cp : {U'a', U'\u00e9', U'\u03a9', U'\u0416', U'\u4e2d', U'\U0001F600', U'\U0010FFFF'}) {
        std::string s;
        utf8::encode(cp, s);
        std::size_t pos = 0;
        CHECK(utf8::decode(s, pos) == cp);
        CHECK_EQ(pos, s.size());
    }
}

TEST(utf8, rejects_invalid_sequences) {
    const char* bad[] = {"\xC0\xAF", "\xE0\x80\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "\x80", "\xE4\xB8"};
    for (const char* b : bad) {
        CHECK(!utf8::valid(b));
        std::size_t pos = 0;
        CHECK(utf8::decode(b, pos) == utf8::kReplacement);
        CHECK_EQ(pos, 1u);
    }
    CHECK(utf8::valid("plain \xE4\xB8\xAD text"));
    CHECK_EQ(utf8::sanitize("a\xFF"
                            "b"),
             std::string("a\xEF\xBF\xBD"
                         "b"));
    CHECK_EQ(utf8::length("\xE4\xB8\xAD\xE6\x96\x87"), 2u);
}

TEST(utf8, surrogates_encode_as_replacement) {
    std::string s;
    utf8::encode(0xD800, s);
    CHECK_EQ(s, std::string("\xEF\xBF\xBD"));
}

TEST(crc, known_vectors) {
    // CRC-32C check value.
    CHECK_EQ(crc32c("123456789", 9), 0xE3069283u);
    CHECK_EQ(crc32c("", 0), 0u);
    std::string zeros(32, '\0');
    CHECK_EQ(crc32c(zeros.data(), zeros.size()), 0x8A9136AAu);
}

TEST(crc, incremental_matches_whole) {
    std::string data;
    for (int i = 0; i < 1000; ++i) data.push_back(static_cast<char>(i * 7));
    std::uint32_t whole = crc32c(data.data(), data.size());
    std::uint32_t part = crc32c(data.data(), 333);
    part = crc32c(data.data() + 333, data.size() - 333, part);
    CHECK_EQ(whole, part);
}

TEST(crc, varint_round_trip) {
    ByteWriter w;
    std::uint64_t vals[] = {0, 1, 127, 128, 300, 16383, 16384, 0xFFFFFFFFull, ~0ull};
    for (auto v : vals) w.put_varint(v);
    std::int64_t svals[] = {0, -1, 1, -64, 64, INT64_MIN, INT64_MAX};
    for (auto v : svals) w.put_svarint(v);
    w.put_string("hello");
    w.put_f64(3.25);
    ByteReader r(w.data());
    for (auto v : vals) CHECK_EQ(r.get_varint(), v);
    for (auto v : svals) CHECK_EQ(r.get_svarint(), v);
    CHECK_EQ(std::string(r.get_string()), std::string("hello"));
    CHECK_EQ(r.get_f64(), 3.25);
    CHECK(r.eof());
    CHECK_THROWS(r.get_u8());
}

TEST(crc, truncated_varint_throws) {
    std::string s = "\xFF\xFF";
    ByteReader r(s);
    CHECK_THROWS(r.get_varint());
}

TEST(json, parse_and_serialize) {
    auto v = json::parse(R"({"a":1,"b":[true,false,null],"c":"x\ny","d":-2.5,"e":{"f":1e3}})");
    CHECK_EQ(v.get_int("a"), 1);
    CHECK(v.find("b")->as_array()[0].as_bool());
    CHECK(v.find("b")->as_array()[2].is_null());
    CHECK_EQ(v.get_string("c"), std::string("x\ny"));
    CHECK_EQ(v.get_double("d"), -2.5);
    CHECK_EQ(v.find("e")->get_double("f"), 1000.0);
    CHECK_EQ(json::serialize(v), std::string(R"({"a":1,"b":[true,false,null],"c":"x\ny","d":-2.5,"e":{"f":1000}})"));
}

TEST(json, unicode_escapes) {
    auto v = json::parse(R"("\u00e9\ud83d\ude00\u4e2d")");
    CHECK_EQ(v.as_string(), std::string("\xC3\xA9\xF0\x9F\x98\x80\xE4\xB8\xAD"));
    CHECK_THROWS(json::parse(R"("\ud83d")"));
    CHECK_THROWS(json::parse(R"("\ude00")"));
    CHECK_EQ(json::serialize(json::Value("\x01")), std::string("\"\\u0001\""));
}

TEST(json, rejects_malformed) {
    const char* bad[] = {"",    "{",     "[1,]",  "{\"a\" 1}", "01",     "1.", "-",
                         "tru", "[1] x", "\"abc", "{\"a\":}",  "\"\t\"", "nul"};
    for (const char* b : bad) CHECK_THROWS(json::parse(b));
    std::string deep(200, '[');
    deep += std::string(200, ']');
    CHECK_THROWS(json::parse(deep));
}

TEST(json, numbers) {
    CHECK(json::parse("9007199254740993").is_int());
    CHECK_EQ(json::parse("9007199254740993").as_int(), 9007199254740993LL);
    CHECK(!json::parse("1.5").is_int());
    CHECK(json::parse("99999999999999999999").is_number());
    CHECK_EQ(json::serialize(json::Value(0.1)), std::string("0.1"));
    CHECK_EQ(json::serialize(json::parse("1e400")), std::string("null"));
}

TEST(json, copy_on_write) {
    json::Value a = json::parse(R"({"x":[1,2]})");
    json::Value b = a;
    b.find("x")->push(3);
    CHECK_EQ(a.find("x")->size(), 2u);
    CHECK_EQ(b.find("x")->size(), 3u);
}

TEST(json, pretty_round_trip) {
    auto v = json::parse(R"({"a":[1,{"b":"c"}],"d":{}})");
    std::string p = json::serialize(v, true);
    CHECK(p.find('\n') != std::string::npos);
    CHECK(json::parse(p) == v);
}
