#include <fstream>
#include <string>
#include <vector>

#include "analysis/analyzer.h"
#include "analysis/porter2.h"
#include "analysis/tokenizer.h"
#include "analysis/unicode.h"
#include "testing.h"

using namespace tarn;

namespace {
std::vector<std::string> texts(std::string_view s) {
    std::vector<Token> toks;
    Tokenizer::tokenize(s, toks);
    std::vector<std::string> out;
    for (auto& t : toks) out.push_back(t.text);
    return out;
}
std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) s += "|";
        s += v[i];
    }
    return s;
}
}  // namespace

TEST(tokenizer, splits_on_non_letters) {
    CHECK_EQ(join(texts("Hello, world! foo_bar-baz  x")), std::string("Hello|world|foo|bar|baz|x"));
    CHECK_EQ(join(texts("")), std::string(""));
    CHECK_EQ(join(texts("  ...  ")), std::string(""));
}

TEST(tokenizer, keeps_apostrophes_and_decimals) {
    CHECK_EQ(join(texts("don't stop 'quoted' 3.14 1,000 end.")), std::string("don't|stop|quoted|3.14|1,000|end"));
    CHECK_EQ(join(texts("it\xE2\x80\x99s")), std::string("it's"));
    CHECK_EQ(join(texts("a.b 3.x")), std::string("a|b|3|x"));
}

TEST(tokenizer, offsets_and_positions) {
    std::vector<Token> toks;
    Tokenizer::tokenize("ab  \xC3\xA9t\xC3\xA9 cd", toks, 5, 100);
    REQUIRE_EQ(toks.size(), 3u);
    CHECK_EQ(toks[0].position, 5u);
    CHECK_EQ(toks[1].position, 6u);
    CHECK_EQ(toks[1].start, 104u);
    CHECK_EQ(toks[1].end, 109u);
    CHECK_EQ(toks[2].start, 110u);
    CHECK_EQ(toks[2].end, 112u);
}

TEST(tokenizer, greek_cyrillic_cjk) {
    CHECK_EQ(join(texts("\xCE\x91\xCE\xB8\xCE\xAE\xCE\xBD\xCE\xB1 \xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0")),
             std::string("\xCE\x91\xCE\xB8\xCE\xAE\xCE\xBD\xCE\xB1|\xD0\x9C\xD0\xBE\xD1\x81\xD0\xBA\xD0\xB2\xD0\xB0"));
    // Han characters become one token each; Latin next to them splits.
    CHECK_EQ(join(texts("\xE4\xB8\xAD\xE6\x96\x87"
                        "abc\xE5\xAD\x97")),
             std::string("\xE4\xB8\xAD|\xE6\x96\x87|abc|\xE5\xAD\x97"));
    // Kana are split per character too.
    CHECK_EQ(texts("\xE3\x81\x82\xE3\x81\x84").size(), 2u);
}

TEST(tokenizer, combining_marks_stay_in_word) {
    // "e" + combining acute + "t"
    CHECK_EQ(join(texts("e\xCC\x81t x")), std::string("e\xCC\x81t|x"));
}

TEST(tokenizer, invalid_utf8_is_a_separator) {
    CHECK_EQ(join(texts("ab\xFF"
                        "cd")),
             std::string("ab|cd"));
}

TEST(unicode, classify) {
    CHECK(unicode::classify(U'a') == unicode::CharClass::Letter);
    CHECK(unicode::classify(U'7') == unicode::CharClass::Digit);
    CHECK(unicode::classify(U'é') == unicode::CharClass::Letter);
    CHECK(unicode::classify(U'ω') == unicode::CharClass::Letter);
    CHECK(unicode::classify(U'ж') == unicode::CharClass::Letter);
    CHECK(unicode::classify(U'中') == unicode::CharClass::Ideograph);
    CHECK(unicode::classify(U'́') == unicode::CharClass::Mark);
    CHECK(unicode::classify(U'٣') == unicode::CharClass::Digit);
    CHECK(unicode::classify(U' ') == unicode::CharClass::Other);
    CHECK(unicode::classify(U'—') == unicode::CharClass::Other);
}

TEST(unicode, case_folding) {
    CHECK_EQ(unicode::fold_case("HeLLo \xC3\x89T\xC3\x89"), std::string("hello \xC3\xA9t\xC3\xA9"));
    // Greek: capital sigma and final sigma fold to sigma; tonos letters too.
    CHECK_EQ(unicode::fold_case("\xCE\xA3\xCE\x9F\xCE\xA6\xCE\x9F\xCE\xA3 \xCF\x82 \xCE\x86"),
             std::string("\xCF\x83\xCE\xBF\xCF\x86\xCE\xBF\xCF\x83 \xCF\x83 \xCE\xAC"));
    // Cyrillic: Ж -> ж, Ё -> ё
    CHECK_EQ(unicode::fold_case("\xD0\x96\xD0\x81"), std::string("\xD0\xB6\xD1\x91"));
    // Latin Extended-A: Ł -> ł, Ÿ -> ÿ
    CHECK_EQ(unicode::fold_case("\xC5\x81\xC5\xB8"), std::string("\xC5\x82\xC3\xBF"));
}

TEST(unicode, accent_folding) {
    CHECK_EQ(unicode::fold_accents("caf\xC3\xA9 na\xC3\xAFve \xC3\xA5ngstr\xC3\xB6m"),
             std::string("cafe naive angstrom"));
    CHECK_EQ(unicode::fold_accents("stra\xC3\x9F"
                                   "e \xC3\xA6on \xC5\x93uvre \xC3\xB8re \xC5\x82\xC3\xB3"
                                   "d\xC5\xBA"),
             std::string("strasse aeon oeuvre ore lodz"));
    // Greek tonos removed: ά -> α
    CHECK_EQ(unicode::fold_accents("\xCE\xAC"), std::string("\xCE\xB1"));
    // Cyrillic ё -> е, but й is kept.
    CHECK_EQ(unicode::fold_accents("\xD1\x91\xD0\xB9"), std::string("\xD0\xB5\xD0\xB9"));
    // Combining marks are removed.
    CHECK_EQ(unicode::fold_accents("e\xCC\x81"), std::string("e"));
    // Vietnamese letters from Latin Extended Additional.
    CHECK_EQ(unicode::fold_accents("\xE1\xBB\x87"), std::string("e"));
}

TEST(analyzer, standard_chain) {
    Analyzer a(Analyzer::named("standard"));
    CHECK_EQ(join(a.terms("The Caf\xC3\xA9 RUNNING")), std::string("the|cafe|running"));
}

TEST(analyzer, english_chain_with_stop_words_and_gaps) {
    Analyzer a(Analyzer::named("english"));
    std::vector<Token> toks;
    a.analyze("The quick foxes are jumping over the lazy dogs", toks);
    std::vector<std::string> t;
    for (auto& x : toks) t.push_back(x.text);
    CHECK_EQ(join(t), std::string("quick|fox|jump|lazi|dog"));
    REQUIRE_EQ(toks.size(), 5u);
    CHECK_EQ(toks[0].position, 1u);
    CHECK_EQ(toks[1].position, 2u);
    CHECK_EQ(toks[2].position, 4u);  // "are" removed, gap kept
    CHECK_EQ(toks[3].position, 7u);
}

TEST(analyzer, keyword_and_simple) {
    Analyzer k(Analyzer::named("keyword"));
    CHECK_EQ(join(k.terms("New York, NY")), std::string("New York, NY"));
    Analyzer s(Analyzer::named("simple"));
    CHECK_EQ(join(s.terms("Caf\xC3\xA9")), std::string("caf\xC3\xA9"));
    CHECK_THROWS(Analyzer::named("klingon"));
}

TEST(analyzer, stop_word_list) {
    CHECK(is_english_stop_word("the"));
    CHECK(is_english_stop_word("yourselves"));
    CHECK(!is_english_stop_word("search"));
    CHECK(!is_english_stop_word(""));
}

TEST(stemmer, basic_examples) {
    CHECK_EQ(porter2_stem("consign"), std::string("consign"));
    CHECK_EQ(porter2_stem("consigned"), std::string("consign"));
    CHECK_EQ(porter2_stem("generously"), std::string("generous"));
    CHECK_EQ(porter2_stem("knightly"), std::string("knight"));
    CHECK_EQ(porter2_stem("skies"), std::string("sky"));
    CHECK_EQ(porter2_stem("a"), std::string("a"));
    CHECK_EQ(porter2_stem(""), std::string(""));
    CHECK_EQ(porter2_stem("caf\xC3\xA9s"), std::string("caf\xC3\xA9s"));  // non-ASCII untouched
}

TEST(stemmer, snowball_vocabulary) {
    std::ifstream in(testing::data_dir() + "/porter2_vocabulary.tsv");
    REQUIRE(in.good());
    std::string line;
    int n = 0;
    int bad = 0;
    while (std::getline(in, line)) {
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string word = line.substr(0, tab);
        std::string want = line.substr(tab + 1);
        std::string got = porter2_stem(word);
        ++n;
        if (got != want) {
            if (++bad < 10) CHECK_EQ(word + " -> " + got, word + " -> " + want);
        }
    }
    CHECK(n > 40000);
    CHECK_EQ(bad, 0);
}
