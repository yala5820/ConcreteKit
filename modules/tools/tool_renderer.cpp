#include <concrete/modules/tools/tool_renderer.hpp>

#include <algorithm>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string_view>

namespace concrete::modules::tools {
namespace {
using core::Value;
using Status = core::OperationStatus;

const char* status_name(Status status) {
    switch (status) {
    case Status::Pending: return "Pending";
    case Status::Accepted: return "Accepted";
    case Status::Running: return "Running";
    case Status::Succeeded: return "Succeeded";
    case Status::Failed: return "Failed";
    case Status::Cancelled: return "Cancelled";
    case Status::TimedOut: return "TimedOut";
    case Status::Unknown: return "Unknown";
    }
    return "Unknown";
}

Value redact(const Value& value, const std::set<std::string>& keys, bool& changed) {
    if (const auto* object = value.get_if<Value::Object>()) {
        Value::Object copy;
        for (const auto& [key, item] : *object) {
            if (keys.count(key)) {
                copy.emplace(key, "[redacted]");
                changed = true;
            } else {
                copy.emplace(key, redact(item, keys, changed));
            }
        }
        return copy;
    }
    if (const auto* array = value.get_if<Value::Array>()) {
        Value::Array copy;
        copy.reserve(array->size());
        for (const auto& item : *array) copy.push_back(redact(item, keys, changed));
        return copy;
    }
    return value;
}

// Write only the requested prefix. Keep the structured view independently owned.
class Writer {
public:
    Writer(tool::ModelToolView& view, std::size_t limit) : view_(view), limit_(limit) {}
    void append(std::string_view s) {
        if (view_.truncated) return;
        auto& out = view_.rendered_content;
        auto n = std::min(limit_ - out.size(), s.size());
        if (n != s.size()) {
            while (n && (static_cast<unsigned char>(s[n]) & 0xc0) == 0x80) --n;
            view_.truncated = true;
        }
        out.append(s.data(), n);
    }
    void value(const Value& v) {
        if (view_.truncated) return;
        switch (v.type()) {
        case Value::Type::Null: append("null"); break;
        case Value::Type::Bool: append(*v.get_if<bool>() ? "true" : "false"); break;
        case Value::Type::Int64: append(std::to_string(*v.get_if<std::int64_t>())); break;
        case Value::Type::Double: {
            std::ostringstream stream;
            stream.imbue(std::locale::classic());
            stream << std::setprecision(std::numeric_limits<double>::max_digits10) << *v.get_if<double>();
            append(stream.str());
            break;
        }
        case Value::Type::String: quoted(*v.get_if<std::string>()); break;
        case Value::Type::Array: {
            append("[");
            bool first = true;
            for (const auto& item : *v.get_if<Value::Array>()) {
                if (view_.truncated) break;
                if (!first) append(",");
                value(item);
                first = false;
            }
            append("]");
            break;
        }
        case Value::Type::Object: {
            append("{");
            bool first = true;
            for (const auto& [key, item] : *v.get_if<Value::Object>()) {
                if (view_.truncated) break;
                if (!first) append(",");
                quoted(key);
                append(":");
                value(item);
                first = false;
            }
            append("}");
            break;
        }
        }
    }
private:
    void quoted(std::string_view s) {
        append("\"");
        std::size_t start = 0;
        for (std::size_t i = 0; i < s.size() && !view_.truncated; ++i) {
            const auto c = static_cast<unsigned char>(s[i]);
            if (c >= 0x20 && c != '"' && c != '\\') continue;
            append(s.substr(start, i - start));
            if (c < 0x20) {
                static constexpr char hex[] = "0123456789abcdef";
                const char escape[] = {'\\', 'u', '0', '0', hex[c >> 4], hex[c & 15]};
                append({escape, sizeof(escape)});
            } else {
                append(c == '"' ? "\\\"" : "\\\\");
            }
            start = i + 1;
        }
        append(s.substr(start));
        append("\"");
    }
    tool::ModelToolView& view_;
    std::size_t limit_;
};
}  // namespace

tool::ModelToolView DefaultToolResultRenderer::render(const tool::ToolCall& call,
                                                       const tool::OperationReceipt& receipt) const {
    tool::ModelToolView view;
    view.call_id = call.call_id;
    view.tool_id = call.tool_id;
    auto output = redact(receipt.raw_output, redacted_keys_, view.redacted);
    const char* status = status_name(receipt.status);
    Writer writer(view, max_bytes_);
    writer.append(status);
    writer.append(": ");
    writer.value(output);
    Value::Object summary;
    summary.emplace("status", status);
    summary.emplace("raw_output", std::move(output));
    view.structured_summary = std::move(summary);
    return view;
}

}  // namespace concrete::modules::tools
