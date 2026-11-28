#include "util/json.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "util/utf8.h"

namespace tarn::json {

namespace {

[[noreturn]] void type_error(const char* want) {
    throw Error(std::string("json: value is not ") + want);
}
}  // namespace

bool Value::as_bool() const {
    if (type_ != Type::Bool) type_error("a bool");
    return bool_;
}
double Value::as_double() const {
    if (type_ != Type::Number) type_error("a number");
    return is_int_ ? static_cast<double>(int_) : num_;
}
std::int64_t Value::as_int() const {
    if (type_ != Type::Number) type_error("a number");
    if (is_int_) return int_;
    if (!std::isfinite(num_) || num_ < -9.2e18 || num_ > 9.2e18) type_error("an integer");
    return static_cast<std::int64_t>(num_);
}
const std::string& Value::as_string() const {
    if (type_ != Type::String) type_error("a string");
    return *str_;
}
const Array& Value::as_array() const {
    if (type_ != Type::Array) type_error("an array");
    return *arr_;
}
Array& Value::as_array() {
    if (type_ != Type::Array) type_error("an array");
    detach();
    return *arr_;
}
const Object& Value::as_object() const {
    if (type_ != Type::Object) type_error("an object");
    return *obj_;
}
Object& Value::as_object() {
    if (type_ != Type::Object) type_error("an object");
    detach();
    return *obj_;
}

void Value::detach() {
    if (arr_ && arr_.use_count() > 1) arr_ = std::make_shared<Array>(*arr_);
    if (obj_ && obj_.use_count() > 1) obj_ = std::make_shared<Object>(*obj_);
}

const Value* Value::find(std::string_view key) const {
    if (type_ != Type::Object) return nullptr;
    for (const auto& m : *obj_)
        if (m.first == key) return &m.second;
    return nullptr;
}
Value* Value::find(std::string_view key) {
    if (type_ != Type::Object) return nullptr;
    detach();
    for (auto& m : *obj_)
        if (m.first == key) return &m.second;
    return nullptr;
}
Value& Value::set(std::string_view key, Value v) {
    if (type_ == Type::Null) *this = Value(Object{});
    auto& o = as_object();
    for (auto& m : o)
        if (m.first == key) {
            m.second = std::move(v);
            return m.second;
        }
    o.emplace_back(std::string(key), std::move(v));
    return o.back().second;
}
void Value::push(Value v) {
    if (type_ == Type::Null) *this = Value(Array{});
    as_array().push_back(std::move(v));
}
std::size_t Value::size() const {
    if (type_ == Type::Array) return arr_->size();
    if (type_ == Type::Object) return obj_->size();
    return 0;
}

std::string Value::get_string(std::string_view key, std::string_view def) const {
    const Value* v = find(key);
    return v && v->is_string() ? v->as_string() : std::string(def);
}
std::int64_t Value::get_int(std::string_view key, std::int64_t def) const {
    const Value* v = find(key);
    return v && v->is_number() ? v->as_int() : def;
}
double Value::get_double(std::string_view key, double def) const {
    const Value* v = find(key);
    return v && v->is_number() ? v->as_double() : def;
}
bool Value::get_bool(std::string_view key, bool def) const {
    const Value* v = find(key);
    return v && v->is_bool() ? v->as_bool() : def;
}

bool Value::operator==(const Value& o) const {
    if (type_ != o.type_) return false;
    switch (type_) {
        case Type::Null:
            return true;
        case Type::Bool:
            return bool_ == o.bool_;
        case Type::Number:
            return as_double() == o.as_double();
        case Type::String:
            return *str_ == *o.str_;
        case Type::Array:
            return *arr_ == *o.arr_;
        case Type::Object:
            return *obj_ == *o.obj_;
    }
    return false;
}

// ---------------------------------------------------------------- parser

namespace {

class Parser {
public:
    Parser(std::string_view s, int max_depth) : s_(s), max_depth_(max_depth) {}

    Value parse_document() {
        skip_ws();
        Value v = parse_value(0);
        skip_ws();
        if (pos_ != s_.size()) error("trailing characters");
        return v;
    }

private:
    [[noreturn]] void error(const std::string& msg) { throw ParseError(msg, pos_); }

    void skip_ws() {
        while (pos_ < s_.size()) {
            char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                ++pos_;
            else
                break;
        }
    }

    bool consume(std::string_view lit) {
        if (s_.substr(pos_, lit.size()) == lit) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    Value parse_value(int depth) {
        if (depth > max_depth_) error("nesting too deep");
        if (pos_ >= s_.size()) error("unexpected end of input");
        char c = s_[pos_];
        switch (c) {
            case '{':
                return parse_object(depth);
            case '[':
                return parse_array(depth);
            case '"':
                return Value(parse_string());
            case 't':
                if (consume("true")) return Value(true);
                break;
            case 'f':
                if (consume("false")) return Value(false);
                break;
            case 'n':
                if (consume("null")) return Value();
                break;
            default:
                if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
        }
        error("unexpected character");
    }

    Value parse_object(int depth) {
        ++pos_;
        Object obj;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return Value(std::move(obj));
        }
        for (;;) {
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != '"') error("expected object key");
            std::string key = parse_string();
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') error("expected ':'");
            ++pos_;
            skip_ws();
            Value v = parse_value(depth + 1);
            bool replaced = false;
            for (auto& m : obj)
                if (m.first == key) {
                    m.second = std::move(v);
                    replaced = true;
                    break;
                }
            if (!replaced) obj.emplace_back(std::move(key), std::move(v));
            skip_ws();
            if (pos_ >= s_.size()) error("unterminated object");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return Value(std::move(obj));
            }
            error("expected ',' or '}'");
        }
    }

    Value parse_array(int depth) {
        ++pos_;
        Array arr;
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return Value(std::move(arr));
        }
        for (;;) {
            skip_ws();
            arr.push_back(parse_value(depth + 1));
            skip_ws();
            if (pos_ >= s_.size()) error("unterminated array");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return Value(std::move(arr));
            }
            error("expected ',' or ']'");
        }
    }

    unsigned hex4() {
        if (pos_ + 4 > s_.size()) error("truncated \\u escape");
        unsigned v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9')
                v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f')
                v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                v |= static_cast<unsigned>(c - 'A' + 10);
            else
                error("bad hex digit in \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        ++pos_;  // opening quote
        std::string out;
        for (;;) {
            if (pos_ >= s_.size()) error("unterminated string");
            char c = s_[pos_];
            if (c == '"') {
                ++pos_;
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20) error("control character in string");
            if (c == '\\') {
                ++pos_;
                if (pos_ >= s_.size()) error("unterminated escape");
                char e = s_[pos_++];
                switch (e) {
                    case '"':
                        out.push_back('"');
                        break;
                    case '\\':
                        out.push_back('\\');
                        break;
                    case '/':
                        out.push_back('/');
                        break;
                    case 'b':
                        out.push_back('\b');
                        break;
                    case 'f':
                        out.push_back('\f');
                        break;
                    case 'n':
                        out.push_back('\n');
                        break;
                    case 'r':
                        out.push_back('\r');
                        break;
                    case 't':
                        out.push_back('\t');
                        break;
                    case 'u': {
                        unsigned cp = hex4();
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (pos_ + 6 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                                pos_ += 2;
                                unsigned lo = hex4();
                                if (lo >= 0xDC00 && lo <= 0xDFFF)
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                else
                                    error("invalid low surrogate");
                            } else {
                                error("unpaired high surrogate");
                            }
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            error("unpaired low surrogate");
                        }
                        utf8::encode(static_cast<char32_t>(cp), out);
                        break;
                    }
                    default:
                        error("invalid escape");
                }
                continue;
            }
            if (static_cast<unsigned char>(c) < 0x80) {
                out.push_back(c);
                ++pos_;
                continue;
            }
            std::size_t start = pos_;
            char32_t cp = utf8::decode(s_, pos_);
            if (cp == utf8::kReplacement && pos_ - start != 3) error("invalid UTF-8 in string");
            out.append(s_.substr(start, pos_ - start));
        }
    }

    Value parse_number() {
        std::size_t start = pos_;
        bool is_int = true;
        if (s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) error("bad number");
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            error("bad number");
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            is_int = false;
            ++pos_;
            if (pos_ >= s_.size() || !(s_[pos_] >= '0' && s_[pos_] <= '9')) error("bad fraction");
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            is_int = false;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !(s_[pos_] >= '0' && s_[pos_] <= '9')) error("bad exponent");
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        std::string lit(s_.substr(start, pos_ - start));
        if (is_int) {
            errno = 0;
            char* end = nullptr;
            long long v = std::strtoll(lit.c_str(), &end, 10);
            if (errno == 0 && end && *end == '\0') return Value(v);
        }
        return Value(std::strtod(lit.c_str(), nullptr));
    }

    std::string_view s_;
    std::size_t pos_ = 0;
    int max_depth_;
};

void indent(std::string& out, int level) {
    out.push_back('\n');
    out.append(static_cast<std::size_t>(level) * 2, ' ');
}

void write_value(const Value& v, std::string& out, bool pretty, int level) {
    switch (v.type()) {
        case Type::Null:
            out += "null";
            break;
        case Type::Bool:
            out += v.as_bool() ? "true" : "false";
            break;
        case Type::Number: {
            if (v.is_int()) {
                out += std::to_string(v.as_int());
            } else {
                double d = v.as_double();
                if (!std::isfinite(d)) {
                    out += "null";
                } else if (d == std::floor(d) && std::fabs(d) < 1e15) {
                    char buf[40];
                    std::snprintf(buf, sizeof buf, "%.0f", d);
                    out += buf;
                } else {
                    char buf[40];
                    std::snprintf(buf, sizeof buf, "%.17g", d);
                    // Prefer the shortest representation that round-trips.
                    for (int prec = 1; prec <= 17; ++prec) {
                        char b2[40];
                        std::snprintf(b2, sizeof b2, "%.*g", prec, d);
                        if (std::strtod(b2, nullptr) == d) {
                            std::memcpy(buf, b2, sizeof b2);
                            break;
                        }
                    }
                    out += buf;
                }
            }
            break;
        }
        case Type::String:
            write_string(v.as_string(), out);
            break;
        case Type::Array: {
            const auto& a = v.as_array();
            out.push_back('[');
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (i) out.push_back(',');
                if (pretty) indent(out, level + 1);
                write_value(a[i], out, pretty, level + 1);
            }
            if (pretty && !a.empty()) indent(out, level);
            out.push_back(']');
            break;
        }
        case Type::Object: {
            const auto& o = v.as_object();
            out.push_back('{');
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (i) out.push_back(',');
                if (pretty) indent(out, level + 1);
                write_string(o[i].first, out);
                out.push_back(':');
                if (pretty) out.push_back(' ');
                write_value(o[i].second, out, pretty, level + 1);
            }
            if (pretty && !o.empty()) indent(out, level);
            out.push_back('}');
            break;
        }
    }
}

}  // namespace

Value parse(std::string_view text, int max_depth) {
    return Parser(text, max_depth).parse_document();
}

void write_string(std::string_view s, std::string& out) {
    static const char* hex = "0123456789abcdef";
    out.push_back('"');
    std::size_t pos = 0;
    while (pos < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[pos]);
        if (c >= 0x80) {
            std::size_t start = pos;
            char32_t cp = utf8::decode(s, pos);
            if (cp == utf8::kReplacement && pos - start != 3)
                out += "\\ufffd";
            else
                out.append(s.substr(start, pos - start));
            continue;
        }
        ++pos;
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(hex[c >> 4]);
                    out.push_back(hex[c & 15]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void serialize_to(const Value& v, std::string& out, bool pretty) {
    write_value(v, out, pretty, 0);
}

std::string serialize(const Value& v, bool pretty) {
    std::string out;
    serialize_to(v, out, pretty);
    return out;
}

}  // namespace tarn::json
