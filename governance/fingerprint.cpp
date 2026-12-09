#include <concrete/governance/fingerprint.hpp>

#include <cstdint>
#include <cstring>
#include <limits>

namespace concrete::governance {
namespace {

using core::Value;

// Keep the contract's runtime approval wire format. Strings carry byte lengths,
// containers carry typed boundaries, and binary64 values use little-endian hex.
void append_string(std::string& out, const std::string& value) {
    out += 'E';
    out += std::to_string(value.size());
    out += ':';
    out += value;
}

void append_value(std::string& out, const Value& value);

void append_object(std::string& out, const Value::Object& object) {
    out += 'G';
    for (const auto& [key, item] : object) {
        append_string(out, key);
        append_value(out, item);
    }
    out += '}';
}

void append_value(std::string& out, const Value& value) {
    switch (value.type()) {
    case Value::Type::Null: out += 'A'; break;
    case Value::Type::Bool: out += *value.get_if<bool>() ? "B1" : "B0"; break;
    case Value::Type::Int64:
        out += 'C';
        out += std::to_string(*value.get_if<std::int64_t>());
        out += ';';
        break;
    case Value::Type::Double: {
        static_assert(sizeof(double) == sizeof(std::uint64_t) && std::numeric_limits<double>::is_iec559,
                      "Tool fingerprints require binary64 numbers");
        static constexpr char hex[] = "0123456789abcdef";
        std::uint64_t bits;
        std::memcpy(&bits, value.get_if<double>(), sizeof(bits));
        out += 'D';
        for (unsigned byte = 0; byte < 8; ++byte, bits >>= 8) {
            out += hex[(bits >> 4) & 15];
            out += hex[bits & 15];
        }
        break;
    }
    case Value::Type::String: append_string(out, *value.get_if<std::string>()); break;
    case Value::Type::Array:
        out += 'F';
        for (const auto& item : *value.get_if<Value::Array>()) append_value(out, item);
        out += ']';
        break;
    case Value::Type::Object: append_object(out, *value.get_if<Value::Object>()); break;
    }
}

}  // namespace

std::string tool_call_fingerprint(const tool::ToolCall& call) {
    std::string out{"F"};
    for (const auto* id : {&call.task_id.value, &call.step_id.value, &call.operation_id.value,
                           &call.call_id, &call.tool_id, &call.tool_version}) append_string(out, *id);
    append_string(out, std::to_string(call.goal_revision.value()));
    append_string(out, std::to_string(call.tool_snapshot_version.value()));
    append_value(out, call.arguments);
    append_object(out, call.host_bound_arguments);
    out += ']';
    return out;
}

}  // namespace concrete::governance
