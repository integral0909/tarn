#include "search/query_parser.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>

namespace tarn {

namespace {

enum class Tok {
    Word,
    Phrase,
    LParen,
    RParen,
    Plus,
    Minus,
    Colon,
    Caret,
    Tilde,
    And,
    Or,
    Not,
    RangeOpen,
    RangeClose,
    To,
    Eof
};

struct Token {
    Tok kind = Tok::Eof;
    std::string text;
    bool wildcard = false;  // Word ended with an unescaped '*'
    bool inclusive = true;  // RangeOpen / RangeClose
    std::string number;     // Tilde / Caret argument (may be empty)
    std::size_t pos = 0;
};

bool is_special(char c) {
    switch (c) {
        case '(':
        case ')':
        case '"':
        case '[':
        case ']':
        case '{':
        case '}':
        case ':':
        case '^':
        case '~':
            return true;
        default:
            return false;
    }
}

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

std::vector<Token> lex(std::string_view s) {
    std::vector<Token> out;
    std::size_t i = 0;
    auto read_number = [&]() {
        std::string n;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.')) n.push_back(s[i++]);
        return n;
    };
    while (i < s.size()) {
        char c = s[i];
        if (is_space(c)) {
            ++i;
            continue;
        }
        Token t;
        t.pos = i;
        switch (c) {
            case '(':
                t.kind = Tok::LParen;
                ++i;
                break;
            case ')':
                t.kind = Tok::RParen;
                ++i;
                break;
            case ':':
                t.kind = Tok::Colon;
                ++i;
                break;
            case '[':
                t.kind = Tok::RangeOpen;
                t.inclusive = true;
                ++i;
                break;
            case '{':
                t.kind = Tok::RangeOpen;
                t.inclusive = false;
                ++i;
                break;
            case ']':
                t.kind = Tok::RangeClose;
                t.inclusive = true;
                ++i;
                break;
            case '}':
                t.kind = Tok::RangeClose;
                t.inclusive = false;
                ++i;
                break;
            case '^':
                t.kind = Tok::Caret;
                ++i;
                t.number = read_number();
                break;
            case '~':
                t.kind = Tok::Tilde;
                ++i;
                t.number = read_number();
                break;
            case '"': {
                t.kind = Tok::Phrase;
                ++i;
                bool closed = false;
                while (i < s.size()) {
                    if (s[i] == '\\' && i + 1 < s.size()) {
                        t.text.push_back(s[i + 1]);
                        i += 2;
                        continue;
                    }
                    if (s[i] == '"') {
                        closed = true;
                        ++i;
                        break;
                    }
                    t.text.push_back(s[i++]);
                }
                if (!closed) throw QueryParseError("unterminated phrase", t.pos);
                break;
            }
            default: {
                if (c == '+' || c == '-' || c == '!') {
                    // At the start of a token these are operators; inside a
                    // word ("foo-bar") they are part of the word.
                    t.kind = c == '!' ? Tok::Not : (c == '+' ? Tok::Plus : Tok::Minus);
                    ++i;
                    break;
                }
                if (c == '&' && i + 1 < s.size() && s[i + 1] == '&') {
                    t.kind = Tok::And;
                    i += 2;
                    break;
                }
                if (c == '|' && i + 1 < s.size() && s[i + 1] == '|') {
                    t.kind = Tok::Or;
                    i += 2;
                    break;
                }
                t.kind = Tok::Word;
                bool escaped_last = false;
                while (i < s.size() && !is_space(s[i]) && !is_special(s[i])) {
                    if (s[i] == '\\' && i + 1 < s.size()) {
                        t.text.push_back(s[i + 1]);
                        i += 2;
                        escaped_last = true;
                        continue;
                    }
                    t.text.push_back(s[i++]);
                    escaped_last = false;
                }
                if (!escaped_last && t.text.size() > 0 && t.text.back() == '*') {
                    t.wildcard = true;
                    t.text.pop_back();
                }
                if (!t.wildcard) {
                    if (t.text == "AND")
                        t.kind = Tok::And;
                    else if (t.text == "OR")
                        t.kind = Tok::Or;
                    else if (t.text == "NOT")
                        t.kind = Tok::Not;
                    else if (t.text == "TO")
                        t.kind = Tok::To;
                }
                break;
            }
        }
        out.push_back(std::move(t));
    }
    Token eof;
    eof.kind = Tok::Eof;
    eof.pos = s.size();
    out.push_back(eof);
    return out;
}

double parse_double(const std::string& s, std::size_t pos) {
    if (s.empty()) throw QueryParseError("expected a number", pos);
    char* end = nullptr;
    errno = 0;
    double d = std::strtod(s.c_str(), &end);
    if (errno != 0 || !end || *end != '\0' || !std::isfinite(d)) throw QueryParseError("bad number '" + s + "'", pos);
    return d;
}

class Parser {
public:
    Parser(const Schema& schema, const std::vector<std::uint32_t>& defaults, std::string_view text)
        : schema_(schema), defaults_(defaults), toks_(lex(text)) {}

    QueryPtr run() {
        if (peek().kind == Tok::Eof) return Query::make_none();
        QueryPtr q = parse_or(defaults_);
        if (peek().kind != Tok::Eof) throw QueryParseError("unexpected token", peek().pos);
        return q;
    }

private:
    const Token& peek() const { return toks_[pos_]; }
    const Token& take() { return toks_[pos_++]; }
    bool at(Tok k) const { return peek().kind == k; }
    void expect(Tok k, const char* what) {
        if (!at(k)) throw QueryParseError(std::string("expected ") + what, peek().pos);
        ++pos_;
    }

    bool starts_clause() const {
        switch (peek().kind) {
            case Tok::Word:
            case Tok::Phrase:
            case Tok::LParen:
            case Tok::Plus:
            case Tok::Minus:
            case Tok::Not:
                return true;
            default:
                return false;
        }
    }

    QueryPtr parse_or(const std::vector<std::uint32_t>& fields) {
        std::vector<Clause> items;
        items.push_back(parse_and(fields));
        for (;;) {
            if (at(Tok::Or)) {
                ++pos_;
                if (!starts_clause()) throw QueryParseError("expected a clause after OR", peek().pos);
                items.push_back(parse_and(fields));
            } else if (starts_clause()) {
                items.push_back(parse_and(fields));
            } else {
                break;
            }
        }
        if (items.size() == 1 && items[0].occur == Occur::Should) return items[0].query;
        return Query::make_bool(std::move(items));
    }

    Clause parse_and(const std::vector<std::uint32_t>& fields) {
        std::vector<Clause> items;
        items.push_back(parse_not(fields));
        while (at(Tok::And)) {
            ++pos_;
            if (!starts_clause()) throw QueryParseError("expected a clause after AND", peek().pos);
            items.push_back(parse_not(fields));
        }
        if (items.size() == 1) return items[0];
        for (auto& c : items)
            if (c.occur == Occur::Should) c.occur = Occur::Must;
        return Clause{Occur::Should, Query::make_bool(std::move(items))};
    }

    Clause parse_not(const std::vector<std::uint32_t>& fields) {
        if (at(Tok::Not)) {
            std::size_t p = take().pos;
            if (!starts_clause()) throw QueryParseError("expected a clause after NOT", p);
            Clause c = parse_not(fields);
            c.occur = Occur::MustNot;
            return c;
        }
        Occur occ = Occur::Should;
        if (at(Tok::Plus)) {
            ++pos_;
            occ = Occur::Must;
        } else if (at(Tok::Minus)) {
            ++pos_;
            occ = Occur::MustNot;
        }
        QueryPtr q = parse_primary(fields);
        if (at(Tok::Caret)) {
            const Token& t = take();
            double b = parse_double(t.number, t.pos);
            if (b < 0) throw QueryParseError("boost must not be negative", t.pos);
            q = std::make_shared<Query>(*q);
            q->boost *= b;
        }
        return Clause{occ, q};
    }

    QueryPtr parse_primary(const std::vector<std::uint32_t>& fields) {
        if (at(Tok::LParen)) {
            ++pos_;
            QueryPtr q = parse_or(fields);
            expect(Tok::RParen, "')'");
            return q;
        }
        if (at(Tok::Word) && toks_[pos_ + 1].kind == Tok::Colon) {
            const Token& name = take();
            ++pos_;  // colon
            if (name.wildcard && name.text.empty()) {
                // "*:*" or "*:x" means all documents
                if (at(Tok::Word) && peek().wildcard && peek().text.empty()) {
                    ++pos_;
                    return Query::make_all();
                }
                throw QueryParseError("'*' field needs '*' value", name.pos);
            }
            const FieldDef* def = schema_.field(name.text);
            if (!def) throw QueryParseError("unknown field '" + name.text + "'", name.pos);
            std::vector<std::uint32_t> one = {def->id};
            if (at(Tok::LParen)) {
                ++pos_;
                QueryPtr q = parse_or(one);
                expect(Tok::RParen, "')'");
                return q;
            }
            if (at(Tok::RangeOpen)) return parse_range(*def);
            return parse_value(one);
        }
        return parse_value(fields);
    }

    QueryPtr parse_range(const FieldDef& def) {
        const Token& open = take();
        auto bound = [&]() -> std::optional<std::string> {
            if (at(Tok::Minus) && toks_[pos_ + 1].kind == Tok::Word) {
                ++pos_;
                return "-" + take().text;
            }
            if (at(Tok::Word)) {
                const Token& t = take();
                if (t.wildcard && t.text.empty()) return std::nullopt;
                return t.wildcard ? t.text + "*" : t.text;
            }
            if (at(Tok::Phrase)) return take().text;
            throw QueryParseError("expected a range bound", peek().pos);
        };
        auto lo = bound();
        expect(Tok::To, "'TO'");
        auto hi = bound();
        if (!at(Tok::RangeClose)) throw QueryParseError("expected ']' or '}'", peek().pos);
        bool hi_incl = take().inclusive;
        if (def.type == FieldType::Numeric) {
            std::optional<double> l, h;
            if (lo) l = parse_double(*lo, open.pos);
            if (hi) h = parse_double(*hi, open.pos);
            return Query::make_numeric_range(def.id, l, h, open.inclusive, hi_incl);
        }
        if (def.type == FieldType::Keyword) return Query::make_keyword_range(def.id, lo, hi, open.inclusive, hi_incl);
        throw QueryParseError("range queries need a numeric or keyword field", open.pos);
    }

    template <class F>
    QueryPtr over_fields(const std::vector<std::uint32_t>& fields, F make) {
        if (fields.empty()) throw QueryParseError("no default field to search", peek().pos);
        if (fields.size() == 1) return make(fields[0]);
        std::vector<Clause> cs;
        for (auto f : fields) cs.push_back(Clause{Occur::Should, make(f)});
        return Query::make_bool(std::move(cs));
    }

    QueryPtr analyzed(std::uint32_t field, const std::string& text, std::uint32_t slop) {
        const FieldDef* def = schema_.field(field);
        if (def->type == FieldType::Numeric) {
            double d = parse_double(text, peek().pos);
            return Query::make_numeric_range(field, d, d, true, true);
        }
        if (def->type == FieldType::Keyword) return Query::make_term(field, text);
        std::vector<tarn::Token> toks;
        schema_.analyzer(field).analyze(text, toks);
        if (toks.empty()) return Query::make_none();
        if (toks.size() == 1) return Query::make_term(field, toks[0].text);
        std::vector<std::string> terms;
        std::vector<std::uint32_t> positions;
        for (auto& t : toks) {
            terms.push_back(t.text);
            positions.push_back(t.position - toks[0].position);
        }
        return Query::make_phrase(field, std::move(terms), std::move(positions), slop);
    }

    QueryPtr parse_value(const std::vector<std::uint32_t>& fields) {
        if (at(Tok::Phrase)) {
            const Token& t = take();
            std::uint32_t slop = 0;
            if (at(Tok::Tilde)) {
                const Token& s = take();
                slop = s.number.empty() ? 0 : static_cast<std::uint32_t>(parse_double(s.number, s.pos));
            }
            std::string text = t.text;
            return over_fields(fields, [&](std::uint32_t f) { return analyzed(f, text, slop); });
        }
        if (!at(Tok::Word)) throw QueryParseError("expected a term", peek().pos);
        const Token& t = take();
        if (t.wildcard && t.text.empty() && fields == defaults_) return Query::make_all();
        if (at(Tok::Tilde)) {
            const Token& s = take();
            int edits = s.number.empty() ? 2 : static_cast<int>(parse_double(s.number, s.pos));
            edits = std::max(0, std::min(edits, 2));
            std::string text = t.text;
            return over_fields(fields, [&](std::uint32_t f) -> QueryPtr {
                const FieldDef* def = schema_.field(f);
                if (def->type != FieldType::Text && def->type != FieldType::Keyword)
                    throw QueryParseError("fuzzy queries need a text or keyword field", t.pos);
                std::string norm = schema_.analyzer(f).normalize(text);
                if (edits == 0) return Query::make_term(f, norm);
                return Query::make_fuzzy(f, norm, edits);
            });
        }
        if (t.wildcard) {
            std::string text = t.text;
            return over_fields(fields, [&](std::uint32_t f) -> QueryPtr {
                const FieldDef* def = schema_.field(f);
                if (def->type == FieldType::Numeric)
                    throw QueryParseError("prefix queries need a text or keyword field", t.pos);
                return Query::make_prefix(f, schema_.analyzer(f).normalize(text));
            });
        }
        std::string text = t.text;
        return over_fields(fields, [&](std::uint32_t f) { return analyzed(f, text, 0); });
    }

    const Schema& schema_;
    const std::vector<std::uint32_t>& defaults_;
    std::vector<Token> toks_;
    std::size_t pos_ = 0;
};

}  // namespace

QueryPtr simplify(const QueryPtr& q) {
    if (q->kind != Query::Kind::Bool) return q;
    std::vector<Clause> out;
    bool has_required = false;
    for (const auto& c : q->clauses) {
        QueryPtr s = simplify(c.query);
        if (s->kind == Query::Kind::None) {
            if (c.occur == Occur::Must || c.occur == Occur::Filter) return Query::make_none();
            continue;  // Should/MustNot of nothing: drop
        }
        if (c.occur == Occur::Must || c.occur == Occur::Filter) has_required = true;
        out.push_back(Clause{c.occur, s});
    }
    bool has_should = false;
    bool has_not = false;
    for (const auto& c : out) {
        if (c.occur == Occur::Should) has_should = true;
        if (c.occur == Occur::MustNot) has_not = true;
    }
    if (out.empty()) return Query::make_none();
    if (!has_required && !has_should) {
        // Purely negative: everything except the excluded documents.
        out.insert(out.begin(), Clause{Occur::Must, Query::make_all()});
        has_required = true;
    }
    if (out.size() == 1 && (out[0].occur == Occur::Should || out[0].occur == Occur::Must) && !has_not) {
        auto inner = std::make_shared<Query>(*out[0].query);
        inner->boost *= q->boost;
        return inner;
    }
    auto b = Query::make_bool(std::move(out));
    b->boost = q->boost;
    return b;
}

QueryParser::QueryParser(const Schema& schema) : schema_(schema), default_fields_(schema.default_field_ids()) {}

QueryParser::QueryParser(const Schema& schema, std::vector<std::uint32_t> default_fields)
    : schema_(schema), default_fields_(std::move(default_fields)) {}

QueryPtr QueryParser::parse(std::string_view text) const {
    Parser p(schema_, default_fields_, text);
    return simplify(p.run());
}

}  // namespace tarn
