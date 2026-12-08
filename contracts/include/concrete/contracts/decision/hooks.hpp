#pragma once

#include <concrete/contracts/decision/completion.hpp>
#include <concrete/contracts/model/types.hpp>
#include <concrete/contracts/tool/guard.hpp>

#include <optional>
#include <string>
#include <vector>

namespace concrete::decision {

struct TaskCreatedPatch {
    core::Value::Object additional_facts;
    core::Value::Object additional_constraints;
};

struct BeforeDecisionPatch {
    core::Value::Object additional_facts;
    core::Value::Object additional_constraints;
    std::optional<std::string> domain_hint;
};

struct BeforeInferencePatch {
    std::vector<model::Message> additional_messages;
    std::optional<model::OutputConstraint> output_constraint;
};

struct AfterInferenceOutcome {
    std::optional<std::string> normalized_text;
    std::optional<core::Error> rejection;
};

struct BeforeActionVerdict {
    tool::GuardVerdict verdict{tool::GuardVerdictKind::Abstain, {}, {}, {}, {}};
    // Replacement for model-supplied arguments only. Even a replacement with
    // Null invalidates prior binding, schema, guard and confirmation checks.
    std::optional<core::Value> revised_arguments;
    bool arguments_modified() const noexcept { return revised_arguments.has_value(); }
};

struct AfterActionPatch {
    std::vector<core::ArtifactId> additional_evidence;
    std::optional<std::string> model_summary_hint;
};

// The composition root binds hooks in a fixed order. The runtime owns
// validation, budget and task advancement. Each returned patch is a proposal.
class ILifecycleHook {
public:
    virtual ~ILifecycleHook() = default;
    virtual TaskCreatedPatch on_task_created(const core::TaskSnapshot&) { return {}; }
    virtual BeforeDecisionPatch before_decision(const core::TaskSnapshot&) { return {}; }
    // Recheck token budget, data permissions, required constraints and final cache identity.
    virtual BeforeInferencePatch before_inference(const core::TaskSnapshot&, const model::ModelRequest&) { return {}; }
    virtual AfterInferenceOutcome after_inference(const core::TaskSnapshot&, const model::ModelResponse&) { return {}; }
    // On resume, evaluate the approval against the current binding and conditions.
    virtual BeforeActionVerdict before_action(const core::TaskSnapshot&, const tool::ToolCall&,
                                              const std::optional<tool::ConfirmationRecord>&) { return {}; }
    virtual AfterActionPatch after_action(const core::TaskSnapshot&, const tool::OperationReceipt&,
                                          const std::optional<tool::ModelToolView>&) { return {}; }
    // An absent assessment abstains. Additional checks cannot override the
    // completion validator or authorize another step outside the task budget.
    virtual std::optional<CompletionCheckResult> before_task_complete(const core::TaskSnapshot&,
                                                                      const core::CompleteProposal&) { return {}; }
    virtual void on_task_finished(const core::TaskSnapshot&, const std::optional<core::Error>&) {}
};

}  // namespace concrete::decision
