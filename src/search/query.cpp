#include "search/query.h"

#include <cstdio>

#include "index/schema.h"

namespace tarn {

QueryPtr Query::make_term(std::uint32_t field, std::string term) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Term;
    q->field = field;
    q->term = std::move(term);
    return q;
}

QueryPtr Query::make_phrase(std::uint32_t field, std::vector<std::string> terms, std::vector<std::uint32_t> positions,
                            std::uint32_t slop) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Phrase;
    q->field = field;
    q->terms = std::move(terms);
    q->positions = std::move(positions);
    q->slop = slop;
    return q;
}

QueryPtr Query::make_prefix(std::uint32_t field, std::string prefix) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Prefix;
    q->field = field;
    q->term = std::move(prefix);
    return q;
}

QueryPtr Query::make_fuzzy(std::uint32_t field, std::string term, int max_edits) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Fuzzy;
    q->field = field;
    q->term = std::move(term);
    q->max_edits = max_edits;
    return q;
}

QueryPtr Query::make_bool(std::vector<Clause> clauses) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Bool;
    q->clauses = std::move(clauses);
    bool required = false;
    for (const auto& c : q->clauses)
        if (c.occur == Occur::Must || c.occur == Occur::Filter) required = true;
    q->min_should = required ? 0 : 1;
    return q;
}

QueryPtr Query::make_all() {
    auto q = std::make_shared<Query>();
    q->kind = Kind::All;
    return q;
}

QueryPtr Query::make_none() {
    auto q = std::make_shared<Query>();
    q->kind = Kind::None;
    return q;
}

QueryPtr Query::make_numeric_range(std::uint32_t field, std::optional<double> lo, std::optional<double> hi,
                                   bool lo_incl, bool hi_incl) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Range;
    q->field = field;
    q->numeric = true;
    q->lo = lo;
    q->hi = hi;
    q->lo_inclusive = lo_incl;
    q->hi_inclusive = hi_incl;
    return q;
}

QueryPtr Query::make_keyword_range(std::uint32_t field, std::optional<std::string> lo, std::optional<std::string> hi,
                                   bool lo_incl, bool hi_incl) {
    auto q = std::make_shared<Query>();
    q->kind = Kind::Range;
    q->field = field;
    q->numeric = false;
    q->klo = std::move(lo);
    q->khi = std::move(hi);
    q->lo_inclusive = lo_incl;
    q->hi_inclusive = hi_incl;
    return q;
}

namespace {
std::string num(double d) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", d);
    return buf;
}
}  // namespace

std::string Query::to_string(const Schema& schema) const {
    auto fname = [&](std::uint32_t f) {
        const FieldDef* d = schema.field(f);
        return d ? d->name : "#" + std::to_string(f);
    };
    std::string s;
    switch (kind) {
        case Kind::Term:
            s = fname(field) + ":" + term;
            break;
        case Kind::Prefix:
            s = fname(field) + ":" + term + "*";
            break;
        case Kind::Fuzzy:
            s = fname(field) + ":" + term + "~" + std::to_string(max_edits);
            break;
        case Kind::Phrase: {
            s = fname(field) + ":\"";
            for (std::size_t i = 0; i < terms.size(); ++i) {
                if (i) s += " ";
                s += terms[i];
            }
            s += "\"";
            if (slop) s += "~" + std::to_string(slop);
            break;
        }
        case Kind::Bool: {
            s = "(";
            for (std::size_t i = 0; i < clauses.size(); ++i) {
                if (i) s += " ";
                switch (clauses[i].occur) {
                    case Occur::Must:
                        s += "+";
                        break;
                    case Occur::MustNot:
                        s += "-";
                        break;
                    case Occur::Filter:
                        s += "#";
                        break;
                    case Occur::Should:
                        break;
                }
                s += clauses[i].query->to_string(schema);
            }
            s += ")";
            break;
        }
        case Kind::Range: {
            s = fname(field) + ":" + (lo_inclusive ? "[" : "{");
            if (numeric) {
                s += lo ? num(*lo) : "*";
                s += " TO ";
                s += hi ? num(*hi) : "*";
            } else {
                s += klo ? *klo : "*";
                s += " TO ";
                s += khi ? *khi : "*";
            }
            s += hi_inclusive ? "]" : "}";
            break;
        }
        case Kind::All:
            s = "*:*";
            break;
        case Kind::None:
            s = "<none>";
            break;
    }
    if (boost != 1.0) s += "^" + num(boost);
    return s;
}

}  // namespace tarn
