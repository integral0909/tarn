#include "index/schema.h"

#include <cmath>

#include "util/error.h"

namespace tarn {

std::string_view field_type_name(FieldType t) {
    switch (t) {
        case FieldType::Text:
            return "text";
        case FieldType::Keyword:
            return "keyword";
        case FieldType::Numeric:
            return "numeric";
    }
    return "unknown";
}

FieldType parse_field_type(std::string_view s) {
    if (s == "text") return FieldType::Text;
    if (s == "keyword") return FieldType::Keyword;
    if (s == "numeric" || s == "number") return FieldType::Numeric;
    throw Error("unknown field type: " + std::string(s));
}

Schema::Schema() {
    add_field("id", FieldType::Keyword, "keyword");
}

const FieldDef& Schema::add_field(std::string_view name, FieldType type, std::string_view analyzer) {
    if (name.empty()) throw Error("empty field name");
    if (by_name_.count(name)) throw Error("field already defined: " + std::string(name));
    FieldDef f;
    f.name = std::string(name);
    f.id = static_cast<std::uint32_t>(fields_.size());
    f.type = type;
    f.analyzer = type == FieldType::Text ? std::string(analyzer) : std::string("keyword");
    analyzers_.push_back(std::make_shared<Analyzer>(Analyzer::named(f.analyzer)));
    by_name_[f.name] = f.id;
    fields_.push_back(f);
    return fields_.back();
}

const FieldDef* Schema::field(std::string_view name) const {
    auto it = by_name_.find(name);
    return it == by_name_.end() ? nullptr : &fields_[it->second];
}

const FieldDef* Schema::field(std::uint32_t id) const {
    return id < fields_.size() ? &fields_[id] : nullptr;
}

const Analyzer& Schema::analyzer(std::uint32_t field) const {
    if (field >= analyzers_.size()) throw Error("unknown field id");
    return *analyzers_[field];
}

std::vector<std::uint32_t> Schema::default_field_ids() const {
    std::vector<std::uint32_t> out;
    if (!default_fields_.empty()) {
        for (auto& n : default_fields_)
            if (auto* f = field(n)) out.push_back(f->id);
        return out;
    }
    for (auto& f : fields_)
        if (f.type == FieldType::Text) out.push_back(f.id);
    return out;
}

Schema Schema::from_json(const json::Value& v) {
    Schema s;
    if (!v.is_object()) throw Error("schema must be a JSON object");
    s.dynamic_ = v.get_bool("dynamic", true);
    s.default_analyzer_ = v.get_string("default_analyzer", "standard");
    Analyzer::named(s.default_analyzer_);  // validate
    if (const auto* fields = v.find("fields")) {
        // Accept either an ordered array of {name, type, analyzer} or an
        // object keyed by field name.
        auto add = [&](const std::string& name, const json::Value& def) {
            if (name == "id") return;
            FieldType t = parse_field_type(def.get_string("type", "text"));
            s.add_field(name, t, def.get_string("analyzer", s.default_analyzer_));
        };
        if (fields->is_array()) {
            for (const auto& f : fields->as_array()) add(f.get_string("name"), f);
        } else if (fields->is_object()) {
            for (const auto& [name, def] : fields->as_object()) add(name, def);
        } else {
            throw Error("schema \"fields\" must be an object or array");
        }
    }
    if (const auto* d = v.find("default_fields")) {
        for (const auto& f : d->as_array()) s.default_fields_.push_back(f.as_string());
    }
    return s;
}

json::Value Schema::to_json() const {
    json::Value v = json::Value::object();
    v.set("dynamic", dynamic_);
    v.set("default_analyzer", default_analyzer_);
    json::Value fields = json::Value::array();
    for (const auto& f : fields_) {
        json::Value d = json::Value::object();
        d.set("name", f.name);
        d.set("type", std::string(field_type_name(f.type)));
        if (f.type == FieldType::Text) d.set("analyzer", f.analyzer);
        fields.push(std::move(d));
    }
    v.set("fields", std::move(fields));
    json::Value df = json::Value::array();
    for (auto& n : default_fields_) df.push(n);
    v.set("default_fields", std::move(df));
    return v;
}

AnalyzedDoc Schema::analyze(const json::Value& doc) {
    return analyze_impl(doc, dynamic_);
}

AnalyzedDoc Schema::analyze_const(const json::Value& doc) const {
    return const_cast<Schema*>(this)->analyze_impl(doc, false);
}

AnalyzedDoc Schema::analyze_impl(const json::Value& doc, bool allow_add) {
    if (!doc.is_object()) throw Error("document must be a JSON object");
    AnalyzedDoc out;
    const json::Value* idv = doc.find("id");
    if (!idv) throw Error("document has no \"id\" field");
    if (idv->is_string())
        out.id = idv->as_string();
    else if (idv->is_int())
        out.id = std::to_string(idv->as_int());
    else
        throw Error("\"id\" must be a string or an integer");
    if (out.id.empty()) throw Error("\"id\" must not be empty");
    out.source = json::serialize(doc);

    AnalyzedField idf;
    idf.field = kIdField;
    idf.tokens.push_back(Token{out.id, 0, 0, static_cast<std::uint32_t>(out.id.size())});
    idf.keyword_dv = out.id;
    out.fields.push_back(std::move(idf));

    for (const auto& [name, value] : doc.as_object()) {
        if (name == "id") continue;
        if (value.is_null()) continue;
        const FieldDef* def = field(name);
        if (!def) {
            if (!allow_add) continue;
            // Infer the type from the first non-null scalar.
            const json::Value* probe = &value;
            if (value.is_array()) {
                probe = nullptr;
                for (const auto& e : value.as_array())
                    if (!e.is_null()) {
                        probe = &e;
                        break;
                    }
                if (!probe) continue;
            }
            if (probe->is_string())
                def = &add_field(name, FieldType::Text, default_analyzer_);
            else if (probe->is_number())
                def = &add_field(name, FieldType::Numeric);
            else if (probe->is_bool())
                def = &add_field(name, FieldType::Keyword);
            else
                continue;  // nested objects are stored but not indexed
        }
        AnalyzedField af;
        af.field = def->id;
        std::vector<const json::Value*> values;
        if (value.is_array()) {
            for (const auto& e : value.as_array())
                if (!e.is_null()) values.push_back(&e);
        } else {
            values.push_back(&value);
        }
        const Analyzer& an = analyzer(def->id);
        std::uint32_t pos = 0;
        for (const json::Value* e : values) {
            switch (def->type) {
                case FieldType::Text: {
                    if (!e->is_string()) throw Error("field \"" + name + "\" expects text");
                    std::size_t before = af.tokens.size();
                    an.analyze(e->as_string(), af.tokens, pos);
                    std::uint32_t used = af.tokens.size() > before ? af.tokens.back().position + 1 : pos;
                    pos = used + kValueGap;
                    break;
                }
                case FieldType::Keyword: {
                    std::string s;
                    if (e->is_string())
                        s = e->as_string();
                    else if (e->is_bool())
                        s = e->as_bool() ? "true" : "false";
                    else if (e->is_int())
                        s = std::to_string(e->as_int());
                    else
                        throw Error("field \"" + name + "\" expects a keyword");
                    if (!af.keyword_dv) af.keyword_dv = s;
                    af.tokens.push_back(Token{s, pos++, 0, static_cast<std::uint32_t>(s.size())});
                    break;
                }
                case FieldType::Numeric: {
                    if (!e->is_number()) throw Error("field \"" + name + "\" expects a number");
                    double d = e->as_double();
                    if (!std::isfinite(d)) throw Error("field \"" + name + "\" has a non-finite number");
                    if (!af.numeric_dv) af.numeric_dv = d;
                    break;
                }
            }
        }
        out.fields.push_back(std::move(af));
    }
    return out;
}

}  // namespace tarn
