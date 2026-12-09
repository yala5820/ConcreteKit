#include <concrete/runtime/loop/hook_chain.hpp>

#include <algorithm>
#include <iterator>
#include <utility>

namespace concrete::runtime {
namespace {
void overlay(core::Value::Object& into, core::Value::Object from) {
    for (auto& field : from) into.insert_or_assign(field.first, std::move(field.second));
}
template<class T> void append(std::vector<T>& into, std::vector<T>& from) {
    into.insert(into.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end()));
}
}

HookChain::HookChain(std::vector<decision::ILifecycleHook*> hooks) : hooks_(std::move(hooks)) {
    hooks_.erase(std::remove(hooks_.begin(), hooks_.end(), nullptr), hooks_.end());
}

decision::TaskCreatedPatch HookChain::run_on_task_created(const core::TaskSnapshot& task) const {
    decision::TaskCreatedPatch result;
    for (auto* hook : hooks_) {
        auto patch = hook->on_task_created(task);
        overlay(result.additional_facts, std::move(patch.additional_facts));
        overlay(result.additional_constraints, std::move(patch.additional_constraints));
    }
    return result;
}

decision::BeforeDecisionPatch HookChain::run_before_decision(const core::TaskSnapshot& task) const {
    decision::BeforeDecisionPatch result;
    for (auto* hook : hooks_) {
        auto patch = hook->before_decision(task);
        overlay(result.additional_facts, std::move(patch.additional_facts));
        overlay(result.additional_constraints, std::move(patch.additional_constraints));
        if (patch.domain_hint && !patch.domain_hint->empty()) result.domain_hint = std::move(patch.domain_hint);
    }
    return result;
}

InferencePatch HookChain::run_before_inference(const core::TaskSnapshot& task, const model::ModelRequest& request) const {
    InferencePatch result;
    for (auto* hook : hooks_) {
        auto patch = hook->before_inference(task, request);
        append(result.additional_messages, patch.additional_messages);
        if (patch.output_constraint) {
            if (patch.output_constraint->required) result.required_constraints.push_back(*patch.output_constraint);
            result.output_constraint = std::move(patch.output_constraint);
        }
    }
    return result;
}

decision::AfterInferenceOutcome HookChain::run_after_inference(const core::TaskSnapshot& task,
                                                               const model::ModelResponse& response) const {
    decision::AfterInferenceOutcome result;
    for (auto* hook : hooks_) {
        auto patch = hook->after_inference(task, response);
        if (patch.normalized_text) result.normalized_text = std::move(patch.normalized_text);
        if (!result.rejection && patch.rejection) result.rejection = std::move(patch.rejection);
    }
    return result;
}

ActionCheck HookChain::run_before_action(const core::TaskSnapshot& task, tool::ToolCall call,
                                         const std::optional<tool::ConfirmationRecord>& confirmation) const {
    ActionCheck result{std::move(call), {}, {}, false};
    for (auto* hook : hooks_) {
        auto patch = hook->before_action(task, result.call, result.arguments_modified ? std::nullopt : confirmation);
        result.verdicts.push_back(std::move(patch.verdict));
        if (patch.revised_arguments) {
            result.call.arguments = std::move(*patch.revised_arguments);
            result.arguments_modified = true;
        }
    }
    // This aggregates hook vetoes only. The dispatcher owns authorization and live preconditions.
    result.outcome = tool::aggregate_guard_verdicts(true, true, true, result.verdicts);
    return result;
}

decision::AfterActionPatch HookChain::run_after_action(const core::TaskSnapshot& task,
        const tool::OperationReceipt& receipt, const std::optional<tool::ModelToolView>& view) const {
    decision::AfterActionPatch result;
    for (auto* hook : hooks_) {
        auto patch = hook->after_action(task, receipt, view);
        append(result.additional_evidence, patch.additional_evidence);
        if (patch.model_summary_hint) result.model_summary_hint = std::move(patch.model_summary_hint);
    }
    return result;
}

void HookChain::merge_completion(std::optional<decision::CompletionCheckResult>& result,
                                 decision::CompletionCheckResult next) {
    if (!result) { result = std::move(next); return; }
    append(result->missing_evidence, next.missing_evidence);
    if (next.status > result->status) {
        result->status = next.status;
        result->reason = std::move(next.reason);
        result->error = std::move(next.error);
    }
}

std::optional<decision::CompletionCheckResult> HookChain::run_before_task_complete(
        const core::TaskSnapshot& task, const core::CompleteProposal& proposal) const {
    std::optional<decision::CompletionCheckResult> result;
    for (auto* hook : hooks_) {
        if (auto check = hook->before_task_complete(task, proposal)) merge_completion(result, std::move(*check));
    }
    return result;
}

void HookChain::run_on_task_finished(const core::TaskSnapshot& task, const std::optional<core::Error>& error) const {
    for (auto* hook : hooks_) hook->on_task_finished(task, error);
}

}  // namespace concrete::runtime
