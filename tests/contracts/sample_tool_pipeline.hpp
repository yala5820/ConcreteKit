#pragma once

#include <concrete/contracts/decision/hooks.hpp>
#include <concrete/contracts/tool/pipeline.hpp>

#include <algorithm>
#include <utility>

namespace concrete::test {

// This fixture accepts exactly an empty argument object and one host-bound device.
// Length framing keeps even delimiter-containing identifiers unambiguous.
inline std::optional<std::string> sample_fingerprint(const tool::ToolCall& call) {
    const auto device = call.host_bound_arguments.find("device");
    if (call.arguments != core::Value::Object{} || call.host_bound_arguments.size() != 1 ||
        device == call.host_bound_arguments.end()) return {};
    const auto* target = device->second.get_if<std::string>();
    if (!target || target->empty()) return {};
    std::string key;
    for (const auto& field : {call.task_id.value, call.step_id.value, call.operation_id.value, call.call_id,
                              call.tool_id, call.tool_version, std::to_string(call.goal_revision.value()),
                              std::to_string(call.tool_snapshot_version.value()), *target}) {
        key += std::to_string(field.size()) + ":" + field;
    }
    return key;
}

class SamplePipeline final : public tool::IToolPipeline {
public:
    SamplePipeline(tool::IToolExecutor& executor, const tool::ISecurityGuard& guard, decision::ILifecycleHook& hook)
        : executor_(executor), guard_(guard), hook_(hook) {}

    core::Result<tool::ToolExecutionResult> invoke(const tool::ToolCall& call, const tool::ToolSnapshot& proposed,
            const tool::SubmissionContext& live, tool::IToolReceiptSink* sink) override {
        using Result = core::Result<tool::ToolExecutionResult>;
        using Status = tool::ToolInvocationStatus;
        using Kind = tool::GuardVerdictKind;
        const auto* original = proposed.find(call.tool_id);
        if (!original || original->tool_version != call.tool_version || proposed.version() != call.tool_snapshot_version) {
            return Result::failure({core::ErrorCode::VersionMismatch, "invalid proposed binding"});
        }
        tool::ToolExecutionResult result;
        const auto& task = live.current_task.task();
        const auto* binding = live.current_tools.find(call.tool_id);
        if (!binding || binding->tool_version != call.tool_version || live.current_tools.version() != proposed.version() ||
            task.task_id != call.task_id || task.goal_revision != call.goal_revision) {
            result.guard_outcome.error_code = core::ErrorCode::VersionMismatch;
            return Result::success(std::move(result));
        }
        const tool::GuardContext context{call, *binding, live.current_task, live.current_granted_permissions,
                                         live.live_environment_facts, live.confirmation};
        const auto& permissions = context.granted_permissions;
        const bool authorized = !binding->required_permissions.empty() && std::all_of(
            binding->required_permissions.begin(), binding->required_permissions.end(), [&](const auto& permission) {
                return std::find(permissions.begin(), permissions.end(), permission) != permissions.end();
            });
        const auto fingerprint = sample_fingerprint(call);
        const auto action = hook_.before_action(live.current_task, call, live.confirmation);
        const bool ready = fingerprint && !action.arguments_modified() && task.state == core::TaskState::Running &&
                           !call.deadline.is_expired(live.now) && !call.cancel_token.is_cancelled();
        const bool confirmed = binding->confirmation_policy != tool::ToolConfirmationPolicy::Required ||
            (fingerprint && live.confirmation && live.confirmation->is_valid_for(call, *fingerprint, live.now));
        result.guard_outcome = tool::aggregate_guard_verdicts(authorized, ready, confirmed,
                                                              {guard_.evaluate(context), action.verdict});
        if (result.guard_outcome.kind == Kind::RequireConfirmation) {
            result.status = Status::ConfirmationRequired;
            const auto& guard = result.guard_outcome.deciding_guard;
            result.confirmation_prompt = tool::ConfirmationPromptInfo{
                guard ? guard->guard_name : "tool-policy",
                guard && guard->confirmation_prompt ? *guard->confirmation_prompt : "Approve this sample?",
                *fingerprint, call.goal_revision, proposed.version()};
        } else if (result.guard_outcome.kind == Kind::Allow) {
            auto receipt = executor_.execute(call, sink);
            if (!receipt.ok()) return Result::failure(receipt.error());
            result.receipt = std::move(receipt).value();
            result.status = result.receipt->status == core::OperationStatus::Accepted ? Status::Accepted : Status::Executed;
        }
        return Result::success(std::move(result));
    }
private:
    tool::IToolExecutor& executor_;
    const tool::ISecurityGuard& guard_;
    decision::ILifecycleHook& hook_;
};

struct ReadyGuard final : tool::ISecurityGuard {
    std::string_view name() const noexcept override { return "ready"; }
    tool::GuardVerdict evaluate(const tool::GuardContext& input) const override {
        const auto it = input.environment_facts.find("ready");
        const bool ready = it != input.environment_facts.end() && it->second == core::Value{true};
        return {ready ? tool::GuardVerdictKind::Abstain : tool::GuardVerdictKind::Deny,
                std::string(name()), "sample readiness", {}, {}};
    }
};

}  // namespace concrete::test
