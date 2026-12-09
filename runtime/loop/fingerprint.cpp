#include "fingerprint.hpp"
#include <concrete/runtime/loop/operation_dispatcher.hpp>

#include <cstring>

namespace concrete::runtime {
using namespace concrete::core;

namespace {
// Exact length-framed identities avoid delimiter and hash collisions. Omit
// transport IDs from progress detection; include them in approval bindings.
void encode(std::string& out, const Value& v) {
    out.push_back(static_cast<char>('A' + static_cast<int>(v.type())));
    switch (v.type()) {
    case Value::Type::Null: break;
    case Value::Type::Bool: out += *v.get_if<bool>() ? '1' : '0'; break;
    case Value::Type::Int64: out += std::to_string(*v.get_if<std::int64_t>()) + ";"; break;
    case Value::Type::Double: {
        static constexpr char hex[] = "0123456789abcdef";
        unsigned char bytes[sizeof(double)];
        std::memcpy(bytes, v.get_if<double>(), sizeof(bytes));
        for (auto b : bytes) { out.push_back(hex[b >> 4]); out.push_back(hex[b & 15]); }
        break;
    }
    case Value::Type::String: {
        const auto& s = *v.get_if<std::string>();
        out += std::to_string(s.size()) + ":" + s;
        break;
    }
    case Value::Type::Array:
        for (const auto& e : *v.get_if<Value::Array>()) encode(out, e);
        out += ']';
        break;
    case Value::Type::Object:
        for (const auto& e : *v.get_if<Value::Object>()) { encode(out, e.first); encode(out, e.second); }
        out += '}';
        break;
    }
}
Value fields(const InferProposal& p) { return Value::Array{"infer", p.purpose, p.constraints, p.context_requirements}; }
Value fields(const ToolCallProposal& p) {
    return Value::Array{"tool", p.tool_id, p.arguments,
        p.tool_snapshot_version ? Value{std::to_string(p.tool_snapshot_version->value())} : Value{}};
}
Value fields(const WorkflowProposal& p) { return Value::Array{"workflow", p.workflow_id, p.arguments}; }
Value fields(const BatchProposal& p) {
    Value::Array a{"batch"};
    for (const auto& call : p.calls) a.push_back(std::visit([](const auto& c) { return fields(c); }, call));
    return a;
}
Value fields(const DelegateProposal& p) {
    Value::Array a{"delegate", static_cast<int>(p.target_mode), static_cast<int>(p.join_policy)};
    for (const auto& g : p.goals) a.emplace_back(Value::Array{g.objective, g.constraints, g.completion_criteria});
    const auto& b = p.child_budget;
    for (auto n : {b.steps, b.inferences, b.input_tokens, b.output_tokens, b.total_tokens, b.retries,
                   b.delegation_depth, b.subtasks}) a.push_back(n ? Value{std::to_string(*n)} : Value{});
    a.push_back(b.total_time ? Value{std::to_string(b.total_time->count())} : Value{});
    return a;
}
// Renewing a timeout alone is not progress on the same question or wait.
Value fields(const WaitProposal& p) { return Value::Array{"wait", p.signal}; }
Value fields(const AskUserProposal& p) { return Value::Array{"ask", p.question}; }
Value fields(const CompleteProposal& p) {
    Value::Array a{"complete", p.output};
    for (const auto& id : p.evidence_artifacts) a.emplace_back(id.value);
    return a;
}
Value fields(const FailProposal& p) { return Value::Array{"fail", static_cast<int>(p.error.code), p.error.message}; }
}

std::string detail::action_fingerprint(const Decision& decision) {
    std::string key;
    encode(key, std::visit([](const auto& proposal) { return fields(proposal); }, decision.proposal));
    return key;
}
std::string confirmation_fingerprint(const tool::ToolCall& c) {
    std::string key;
    encode(key, Value::Array{c.task_id.value, c.step_id.value, c.operation_id.value, c.call_id, c.tool_id,
        c.tool_version, std::to_string(c.goal_revision.value()), std::to_string(c.tool_snapshot_version.value()),
        c.arguments, c.host_bound_arguments});
    return key;
}
}  // namespace concrete::runtime
