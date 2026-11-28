#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace tarn {

class Schema;

struct Query;
using QueryPtr = std::shared_ptr<Query>;

enum class Occur { Must, Should, MustNot, Filter };

struct Clause {
    Occur occur;
    QueryPtr query;
};

// Query tree. Field ids refer to the schema of the snapshot the query was
// parsed against. Terms are already normalized by the field analyzer.
struct Query {
    enum class Kind { Term, Phrase, Bool, Prefix, Fuzzy, Range, All, None };

    Kind kind = Kind::None;
    double boost = 1.0;

    std::uint32_t field = 0;
    std::string term;  // Term, Prefix, Fuzzy

    // Phrase: terms and their relative positions (gaps from stop words
    // are kept), and the allowed slop.
    std::vector<std::string> terms;
    std::vector<std::uint32_t> positions;
    std::uint32_t slop = 0;

    int max_edits = 2;  // Fuzzy

    std::vector<Clause> clauses;  // Bool
    // Bool: minimum number of Should clauses that must match. The parser
    // sets 1 when there are no Must/Filter clauses, otherwise 0.
    std::uint32_t min_should = 0;

    // Range over numeric doc values, or keyword values for keyword fields.
    bool numeric = true;
    std::optional<double> lo, hi;
    std::optional<std::string> klo, khi;
    bool lo_inclusive = true;
    bool hi_inclusive = true;

    static QueryPtr make_term(std::uint32_t field, std::string term);
    static QueryPtr make_phrase(std::uint32_t field, std::vector<std::string> terms,
                                std::vector<std::uint32_t> positions, std::uint32_t slop);
    static QueryPtr make_prefix(std::uint32_t field, std::string prefix);
    static QueryPtr make_fuzzy(std::uint32_t field, std::string term, int max_edits);
    static QueryPtr make_bool(std::vector<Clause> clauses);
    static QueryPtr make_all();
    static QueryPtr make_none();
    static QueryPtr make_numeric_range(std::uint32_t field, std::optional<double> lo, std::optional<double> hi,
                                       bool lo_incl, bool hi_incl);
    static QueryPtr make_keyword_range(std::uint32_t field, std::optional<std::string> lo,
                                       std::optional<std::string> hi, bool lo_incl, bool hi_incl);

    // Debug form, e.g. +body:fox body:"quick brown"~1 -tag:x
    std::string to_string(const Schema& schema) const;
};

}  // namespace tarn
