#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "analysis/analyzer.h"
#include "util/json.h"

namespace tarn {

enum class FieldType : std::uint8_t {
    Text = 1,     // analyzed, positions, norms, BM25 scored
    Keyword = 2,  // exact terms, keyword doc values (sort, facets)
    Numeric = 3,  // numeric doc values (range filters, sort)
};

std::string_view field_type_name(FieldType t);
FieldType parse_field_type(std::string_view s);

struct FieldDef {
    std::string name;
    std::uint32_t id = 0;
    FieldType type = FieldType::Text;
    std::string analyzer = "standard";
};

// One analyzed field value of a document.
struct AnalyzedField {
    std::uint32_t field = 0;
    std::vector<Token> tokens;              // Text and Keyword fields
    std::optional<std::string> keyword_dv;  // first keyword value
    std::optional<double> numeric_dv;       // first numeric value
};

struct AnalyzedDoc {
    std::string id;
    std::string source;  // compact JSON of the whole document
    std::vector<AnalyzedField> fields;
};

// Field definitions shared by every segment of an index. Field ids are
// assigned once and never reused. Field 0 is always "id" (keyword).
//
// With dynamic mapping on, unknown fields are added when first seen:
// strings become text fields with the default analyzer, numbers become
// numeric fields and booleans keyword fields.
class Schema {
public:
    static constexpr std::uint32_t kIdField = 0;
    static constexpr std::uint32_t kValueGap = 100;  // position gap between array values

    Schema();
    static Schema from_json(const json::Value& v);
    json::Value to_json() const;

    const FieldDef* field(std::string_view name) const;
    const FieldDef* field(std::uint32_t id) const;
    const std::vector<FieldDef>& fields() const { return fields_; }
    const FieldDef& add_field(std::string_view name, FieldType type, std::string_view analyzer = "standard");

    const Analyzer& analyzer(std::uint32_t field) const;
    const std::vector<std::string>& default_fields() const { return default_fields_; }
    void set_default_fields(std::vector<std::string> f) { default_fields_ = std::move(f); }
    bool dynamic() const { return dynamic_; }
    void set_dynamic(bool d) { dynamic_ = d; }
    const std::string& default_analyzer() const { return default_analyzer_; }

    // Analyzes a JSON object. Adds dynamic fields when allowed; throws
    // Error for documents without a usable "id" or with bad field values.
    AnalyzedDoc analyze(const json::Value& doc);
    // Same, but never changes the schema (unknown fields are ignored).
    AnalyzedDoc analyze_const(const json::Value& doc) const;

    // Text fields used when a query term has no field prefix.
    std::vector<std::uint32_t> default_field_ids() const;

private:
    AnalyzedDoc analyze_impl(const json::Value& doc, bool allow_add);
    std::vector<FieldDef> fields_;
    std::map<std::string, std::uint32_t, std::less<>> by_name_;
    std::vector<std::shared_ptr<Analyzer>> analyzers_;
    std::vector<std::string> default_fields_;
    std::string default_analyzer_ = "standard";
    bool dynamic_ = true;
};

}  // namespace tarn
