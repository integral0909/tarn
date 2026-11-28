#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "index/schema.h"
#include "search/query.h"
#include "util/error.h"

namespace tarn {

class QueryParseError : public Error {
public:
    QueryParseError(const std::string& msg, std::size_t pos)
        : Error("query: " + msg + " at position " + std::to_string(pos)), pos_(pos) {}
    std::size_t pos() const { return pos_; }

private:
    std::size_t pos_;
};

// Parses the query language:
//
//   term  "phrase"  "phrase"~2  field:term  field:(a OR b)
//   a AND b   a OR b   NOT a   +required  -excluded   (grouping)
//   prefix*   fuzzy~1   term^2.5   price:[10 TO 20]   price:{* TO 5]
//   *  (all documents)
//
// Terms without a field go to the schema's default text fields. Words are
// analyzed with the field's analyzer; a word that produces several tokens
// becomes a phrase. Implicit operator between clauses is OR. NOT binds
// tighter than AND, which binds tighter than OR.
class QueryParser {
public:
    explicit QueryParser(const Schema& schema);
    QueryParser(const Schema& schema, std::vector<std::uint32_t> default_fields);

    QueryPtr parse(std::string_view text) const;

private:
    const Schema& schema_;
    std::vector<std::uint32_t> default_fields_;
};

// Removes None clauses, unwraps single-clause booleans and turns purely
// negative booleans into "all documents except".
QueryPtr simplify(const QueryPtr& q);

}  // namespace tarn
