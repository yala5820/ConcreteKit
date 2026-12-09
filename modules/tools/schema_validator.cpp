#include <concrete/modules/tools/schema_validator.hpp>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <string_view>

namespace concrete::modules::tools {
namespace {

using core::Value;
using Result = core::Result<void>;
using Type = Value::Type;

Result invalid(std::string message) {
    return Result::failure({core::ErrorCode::InvalidArgument, std::move(message), "SchemaValidator"});
}

bool numeric(const Value& v) { return v.type() == Type::Double || v.type() == Type::Int64; }

// Schema integers may be stored as integral doubles, including bounds larger
// than any possible string or array on the host.
bool size_bound(const Value& v) {
    if (const auto* i = v.get_if<std::int64_t>()) return *i >= 0;
    const auto* d = v.get_if<double>();
    return d && *d >= 0 && std::trunc(*d) == *d;
}

int compare_size(std::size_t size, const Value& bound) {
    if (const auto* i = bound.get_if<std::int64_t>()) {
        const auto limit = static_cast<std::uint64_t>(*i);
        return (size > limit) - (size < limit);
    }
    const auto d = *bound.get_if<double>();
    if (d >= std::ldexp(1.0, std::numeric_limits<std::size_t>::digits)) return -1;
    const auto limit = static_cast<std::size_t>(d);
    return (size > limit) - (size < limit);
}

// Compare a signed 64-bit integer to a finite double without rounding large
// integers or converting an out-of-range double to an integer.
int compare_mixed(std::int64_t i, double d) {
    if (d >= 0x1p63) return -1;
    if (d < -0x1p63) return 1;
    const auto whole = static_cast<std::int64_t>(d);
    if (i != whole) return i < whole ? -1 : 1;
    return (std::trunc(d) > d) - (std::trunc(d) < d);
}

int compare_numbers(const Value& a, const Value& b) {
    if (const auto* i = a.get_if<std::int64_t>()) {
        if (const auto* j = b.get_if<std::int64_t>()) return (*i > *j) - (*i < *j);
        return compare_mixed(*i, *b.get_if<double>());
    }
    if (const auto* j = b.get_if<std::int64_t>()) return -compare_mixed(*j, *a.get_if<double>());
    const double x = *a.get_if<double>(), y = *b.get_if<double>();
    return (x > y) - (x < y);
}

bool json_equal(const Value& a, const Value& b) {
    if (numeric(a) && numeric(b)) return compare_numbers(a, b) == 0;
    if (a.type() != b.type()) return false;
    if (const auto* array = a.get_if<Value::Array>()) {
        const auto& other = *b.get_if<Value::Array>();
        return std::equal(array->begin(), array->end(), other.begin(), other.end(), json_equal);
    }
    if (const auto* obj = a.get_if<Value::Object>()) {
        const auto& other = *b.get_if<Value::Object>();
        return std::equal(obj->begin(), obj->end(), other.begin(), other.end(), [](const auto& x, const auto& y) {
            return x.first == y.first && json_equal(x.second, y.second);
        });
    }
    return a == b;
}

// JSON Schema counts Unicode scalar values, including supplementary characters.
std::optional<std::size_t> string_length(std::string_view s) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < s.size(); ++count) {
        const auto first = static_cast<unsigned char>(s[i++]);
        if (first < 0x80) continue;
        if (first < 0xc2 || first > 0xf4) return {};
        const unsigned tail = first < 0xe0 ? 1 : (first < 0xf0 ? 2 : 3);
        if (tail > s.size() - i) return {};
        unsigned scalar = first & (0x7f >> (tail + 1));
        for (unsigned j = 0; j < tail; ++j) {
            const auto byte = static_cast<unsigned char>(s[i++]);
            if ((byte & 0xc0) != 0x80) return {};
            scalar = (scalar << 6) | (byte & 0x3f);
        }
        if ((tail == 2 && scalar < 0x800) || (tail == 3 && scalar < 0x10000) ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff) return {};
    }
    return count;
}

bool json_value(const Value& v) {
    if (const auto* d = v.get_if<double>()) return std::isfinite(*d);
    if (const auto* s = v.get_if<std::string>()) return string_length(*s).has_value();
    if (const auto* a = v.get_if<Value::Array>()) return std::all_of(a->begin(), a->end(), json_value);
    if (const auto* o = v.get_if<Value::Object>()) return std::all_of(o->begin(), o->end(), [](const auto& p) {
        return string_length(p.first) && json_value(p.second);
    });
    return true;
}

constexpr std::string_view type_names[] = {"null", "boolean", "integer", "number", "string", "array", "object"};
bool matches_type(std::string_view name, const Value& v) {
    if (name == "number") return numeric(v);
    if (name == "integer" && v.type() == Type::Double) {
        const auto d = *v.get_if<double>();
        return std::trunc(d) == d;
    }
    return name == type_names[static_cast<unsigned>(v.type())];
}

const Value* field(const Value::Object& object, const std::string& key) {
    const auto it = object.find(key);
    return it == object.end() ? nullptr : &it->second;
}

Result check_schema(const Value& schema) {
    const auto* object = schema.get_if<Value::Object>();
    if (!object) return invalid("Schema must be an object");
    for (const auto& [key, v] : *object) {
        if (key == "type") {
            const auto* name = v.get_if<std::string>();
            if (!name || std::find(std::begin(type_names), std::end(type_names), *name) == std::end(type_names))
                return invalid("Unknown schema type");
        } else if (key == "required") {
            const auto* keys = v.get_if<Value::Array>();
            if (!keys) return invalid("required must be an array");
            std::set<std::string_view> seen;
            for (const auto& item : *keys) {
                const auto* name = item.get_if<std::string>();
                if (!name || !seen.insert(*name).second) return invalid("Invalid required property name");
            }
        } else if (key == "properties") {
            const auto* props = v.get_if<Value::Object>();
            if (!props) return invalid("properties must be an object");
            for (const auto& prop : *props) {
                auto result = check_schema(prop.second);
                if (!result.ok()) return result;
            }
        } else if (key == "items") {
            auto result = check_schema(v);
            if (!result.ok()) return result;
        } else if (key == "additionalProperties") {
            if (v.type() != Type::Bool) return invalid("additionalProperties must be boolean");
        } else if (key == "enum") {
            const auto* choices = v.get_if<Value::Array>();
            if (!choices || choices->empty()) return invalid("enum must be a nonempty array");
            for (auto it = choices->begin(); it != choices->end(); ++it) {
                if (std::any_of(choices->begin(), it, [&](const auto& other) { return json_equal(other, *it); }))
                    return invalid("Duplicate enum choice");
            }
        } else if (key == "minimum" || key == "maximum") {
            if (!numeric(v)) return invalid(key + " must be a number");
        } else if (key == "minLength" || key == "maxLength" || key == "minItems" || key == "maxItems") {
            if (!size_bound(v)) return invalid(key + " must be a nonnegative integer");
        } else {
            return invalid("Unsupported schema keyword: " + key);
        }
    }
    return Result::success();
}

Result check_instance(const Value::Object& schema, const Value& v) {
    if (const auto* type = field(schema, "type"); type && !matches_type(*type->get_if<std::string>(), v))
        return invalid("Value does not match required type");
    if (const auto* e = field(schema, "enum")) {
        const auto& choices = *e->get_if<Value::Array>();
        if (std::none_of(choices.begin(), choices.end(), [&](const auto& item) { return json_equal(v, item); }))
            return invalid("Value is outside enum");
    }
    if (numeric(v)) {
        const auto* low = field(schema, "minimum");
        const auto* high = field(schema, "maximum");
        if ((low && compare_numbers(v, *low) < 0) || (high && compare_numbers(v, *high) > 0))
            return invalid("Value is outside numeric bounds");
    }
    if (v.type() == Type::String || v.type() == Type::Array) {
        const bool string = v.type() == Type::String;
        const auto size = string ? *string_length(*v.get_if<std::string>()) : v.get_if<Value::Array>()->size();
        const auto* low = field(schema, string ? "minLength" : "minItems");
        const auto* high = field(schema, string ? "maxLength" : "maxItems");
        if ((low && compare_size(size, *low) < 0) || (high && compare_size(size, *high) > 0))
            return invalid("Value is outside size bounds");
    }
    if (const auto* array = v.get_if<Value::Array>()) {
        if (const auto* items = field(schema, "items")) {
            for (const auto& item : *array) {
                auto result = check_instance(*items->get_if<Value::Object>(), item);
                if (!result.ok()) return result;
            }
        }
    }
    if (const auto* object = v.get_if<Value::Object>()) {
        if (const auto* required = field(schema, "required")) {
            for (const auto& k : *required->get_if<Value::Array>())
                if (!object->count(*k.get_if<std::string>())) return invalid("Missing required property");
        }
        const auto* properties = field(schema, "properties");
        const auto* additional = field(schema, "additionalProperties");
        for (const auto& [key, item] : *object) {
            const auto* property = properties ? field(*properties->get_if<Value::Object>(), key) : nullptr;
            if (property) {
                auto result = check_instance(*property->get_if<Value::Object>(), item);
                if (!result.ok()) return result;
            } else if (additional && !*additional->get_if<bool>()) {
                return invalid("Unexpected property");
            }
        }
    }
    return Result::success();
}

}  // namespace

core::Result<void> SchemaValidator::validate(const core::Value& schema, const core::Value& instance) {
    if (!json_value(schema) || !json_value(instance)) return invalid("Invalid JSON number or string");
    auto valid = check_schema(schema);
    if (!valid.ok()) return valid;
    return check_instance(*schema.get_if<Value::Object>(), instance);
}

}  // namespace concrete::modules::tools
