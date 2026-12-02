#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "util/error.h"

namespace tarn::json {

// Declared before the Array and Object aliases so that GCC's -Wshadow
// does not see the enumerators as shadowing them.
enum class Type { Null, Bool, Number, String, Array, Object };

class Value;
using Array = std::vector<Value>;
using Member = std::pair<std::string, Value>;
using Object = std::vector<Member>;  // keeps insertion order

// A JSON value. Numbers keep an exact int64 when the literal was an
// integer that fits, and a double otherwise.
class Value {
public:
    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::Bool), bool_(b) {}
    Value(int v) : Value(static_cast<long long>(v)) {}
    Value(unsigned v) : Value(static_cast<long long>(v)) {}
    Value(long v) : Value(static_cast<long long>(v)) {}
    Value(long long v)
        : type_(Type::Number), is_int_(true), int_(static_cast<std::int64_t>(v)), num_(static_cast<double>(v)) {}
    Value(unsigned long v) : Value(static_cast<long long>(v)) {}
    Value(unsigned long long v) : Value(static_cast<long long>(v)) {}
    Value(double d) : type_(Type::Number), num_(d) {}
    Value(const char* s) : type_(Type::String), str_(std::make_shared<std::string>(s)) {}
    Value(std::string s) : type_(Type::String), str_(std::make_shared<std::string>(std::move(s))) {}
    Value(std::string_view s) : Value(std::string(s)) {}
    Value(Array a) : type_(Type::Array), arr_(std::make_shared<Array>(std::move(a))) {}
    Value(Object o) : type_(Type::Object), obj_(std::make_shared<Object>(std::move(o))) {}

    static Value array() { return Value(Array{}); }
    static Value object() { return Value(Object{}); }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_int() const { return type_ == Type::Number && is_int_; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool() const;
    double as_double() const;
    std::int64_t as_int() const;
    const std::string& as_string() const;
    const Array& as_array() const;
    Array& as_array();
    const Object& as_object() const;
    Object& as_object();

    // Object helpers. find() returns nullptr when the key is missing or
    // this is not an object.
    const Value* find(std::string_view key) const;
    Value* find(std::string_view key);
    // Inserts or replaces a member.
    Value& set(std::string_view key, Value v);
    // Appends to an array.
    void push(Value v);
    std::size_t size() const;

    // Typed lookups with defaults.
    std::string get_string(std::string_view key, std::string_view def = "") const;
    std::int64_t get_int(std::string_view key, std::int64_t def = 0) const;
    double get_double(std::string_view key, double def = 0) const;
    bool get_bool(std::string_view key, bool def = false) const;

    bool operator==(const Value& o) const;

private:
    void detach();  // copy-on-write for shared containers
    Type type_ = Type::Null;
    bool bool_ = false;
    bool is_int_ = false;
    std::int64_t int_ = 0;
    double num_ = 0;
    std::shared_ptr<std::string> str_;
    std::shared_ptr<Array> arr_;
    std::shared_ptr<Object> obj_;
};

class ParseError : public Error {
public:
    ParseError(const std::string& msg, std::size_t offset)
        : Error("json: " + msg + " at offset " + std::to_string(offset)), offset_(offset) {}
    std::size_t offset() const { return offset_; }

private:
    std::size_t offset_;
};

// Parses one JSON document. Trailing non-whitespace is an error.
Value parse(std::string_view text, int max_depth = 128);

// Serializes compactly, or with two-space indentation when pretty.
std::string serialize(const Value& v, bool pretty = false);
void serialize_to(const Value& v, std::string& out, bool pretty = false);

// Appends a JSON string literal (with quotes) for s.
void write_string(std::string_view s, std::string& out);

}  // namespace tarn::json
