#include "canonical.hpp"

#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string_view>

namespace concrete::modules::context::detail {
namespace {

// Reject overlong encodings, UTF-16 surrogates and values beyond U+10FFFF.
std::size_t code_point_size(std::string_view text, std::size_t at) {
    const auto lead = static_cast<unsigned char>(text[at]);
    if (lead < 0x80) return 1;
    if (lead < 0xc2 || lead > 0xf4) return 0;
    const std::size_t size = lead < 0xe0 ? 2 : (lead < 0xf0 ? 3 : 4);
    if (size > text.size() - at) return 0;
    const auto second = static_cast<unsigned char>(text[at + 1]);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) return 0;
    for (std::size_t i = 1; i < size; ++i) {
        if ((static_cast<unsigned char>(text[at + i]) & 0xc0) != 0x80) return 0;
    }
    return size;
}

void quote(std::ostream& out, std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    out.put('"');
    for (unsigned char c : text) {
        if (c < 0x20) {
            out << "\\u00" << hex[c >> 4] << hex[c & 15];
        } else {
            if (c == '"' || c == '\\') out.put('\\');
            out.put(static_cast<char>(c));
        }
    }
    out.put('"');
}

void write(std::ostream& out, const core::Value& value) {
    using V = core::Value;
    switch (value.type()) {
    case V::Type::Null: out << "null"; break;
    case V::Type::Bool: out << (*value.get_if<bool>() ? "true" : "false"); break;
    case V::Type::Int64: out << *value.get_if<std::int64_t>(); break;
    case V::Type::Double: {
        const auto d = *value.get_if<double>();
        if (std::isfinite(d)) out << d;
        else quote(out, std::isnan(d) ? "NaN" : (d < 0 ? "-Infinity" : "Infinity"));
        break;
    }
    case V::Type::String: quote(out, *value.get_if<std::string>()); break;
    case V::Type::Array: {
        out.put('[');
        bool first = true;
        for (const auto& item : *value.get_if<V::Array>()) {
            if (!first) out.put(',');
            write(out, item);
            first = false;
        }
        out.put(']');
        break;
    }
    case V::Type::Object: {
        out.put('{');
        bool first = true;
        for (const auto& [key, item] : *value.get_if<V::Object>()) {
            if (!first) out.put(',');
            quote(out, key);
            out.put(':');
            write(out, item);
            first = false;
        }
        out.put('}');
        break;
    }
    }
}
}  // namespace

std::string utf8_text(std::string text) {
    std::string repaired;
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size();) {
        const auto size = code_point_size(text, i);
        if (size) {
            i += size;
        } else {
            repaired.append(text, start, i - start);
            repaired += u8"\uFFFD";
            start = ++i;
        }
    }
    if (!start) return text;
    repaired.append(text, start, text.size() - start);
    return repaired;
}

std::string canonical(const core::Value& value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<double>::max_digits10);
    write(out, value);
    return utf8_text(out.str());
}

std::string tool_catalog(const model::ModelToolSet& tools) {
    core::Value::Array catalog;
    for (const auto& spec : tools.tools) {
        catalog.emplace_back(core::Value::Object{{"tool_id", spec.tool_id}, {"tool_version", spec.tool_version},
            {"description", spec.description}, {"input_schema", spec.input_schema}});
    }
    return canonical(std::move(catalog));
}
}  // namespace concrete::modules::context::detail
