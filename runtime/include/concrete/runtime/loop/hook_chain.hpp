#pragma once

#include <concrete/contracts/decision/hooks.hpp>

namespace concrete::runtime {

struct InferencePatch : decision::BeforeInferencePatch {
    std::vector<model::OutputConstraint> required_constraints;
    bool modified() const noexcept { return !additional_messages.empty() || output_constraint.has_value(); }
};
struct ActionCheck {
    tool::ToolCall call;
    std::vector<tool::GuardVerdict> verdicts;
    // Allow permits forwarding to the dispatcher for full submission checks.
    tool::MonotonicGuardOutcome outcome;
    bool arguments_modified = false;
};

// The composition root owns the hooks. Shared hooks must support concurrent tasks.
class HookChain {
public:
    explicit HookChain(std::vector<decision::ILifecycleHook*> hooks = {});
    bool empty() const noexcept { return hooks_.empty(); }
    decision::TaskCreatedPatch run_on_task_created(const core::TaskSnapshot&) const;
    decision::BeforeDecisionPatch run_before_decision(const core::TaskSnapshot&) const;
    InferencePatch run_before_inference(const core::TaskSnapshot&, const model::ModelRequest&) const;
    decision::AfterInferenceOutcome run_after_inference(const core::TaskSnapshot&, const model::ModelResponse&) const;
    ActionCheck run_before_action(const core::TaskSnapshot&, tool::ToolCall,
                                  const std::optional<tool::ConfirmationRecord>&) const;
    decision::AfterActionPatch run_after_action(const core::TaskSnapshot&, const tool::OperationReceipt&,
                                               const std::optional<tool::ModelToolView>&) const;
    std::optional<decision::CompletionCheckResult> run_before_task_complete(
        const core::TaskSnapshot&, const core::CompleteProposal&) const;
    void run_on_task_finished(const core::TaskSnapshot&, const std::optional<core::Error>&) const;

    static void merge_completion(std::optional<decision::CompletionCheckResult>&,
                                 decision::CompletionCheckResult);
private:
    std::vector<decision::ILifecycleHook*> hooks_;
};

}  // namespace concrete::runtime
