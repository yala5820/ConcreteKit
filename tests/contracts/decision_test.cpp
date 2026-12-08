#include <concrete/contracts/decision/hooks.hpp>
#include <concrete/contracts/decision/policy.hpp>

#include "ck_test.hpp"

#include <array>
#include <type_traits>
#include <utility>

using namespace concrete::decision;
namespace core = concrete::core;
namespace model = concrete::model;
namespace tool = concrete::tool;

namespace {
class SamplePolicy final : public IDecisionPolicy {
public:
    core::Result<core::Decision> decide(const DecisionInput& input) override {
        using Result = core::Result<core::Decision>;
        const auto& task = input.task.task();
        if (input.model_response &&
            (input.model_response->goal_revision != task.goal_revision ||
             input.model_response->task_id != task.task_id ||
             input.model_response->tool_snapshot_version != input.tools.version())) {
            return Result::failure({core::ErrorCode::StaleDecision, "model response is stale"});
        }
        core::Decision step{core::StepId{"next"}, task.goal_revision, task.plan_revision, "check receipt",
                            core::WaitProposal{"receipt", task.deadline}};
        if (input.last_tool_result && input.last_tool_result->status == tool::ToolInvocationStatus::Executed &&
            input.last_tool_result->receipt && input.last_tool_result->receipt->status == core::OperationStatus::Succeeded) {
            const auto& receipt = *input.last_tool_result->receipt;
            step.proposal = core::CompleteProposal{receipt.raw_output, receipt.evidence_artifacts};
        }
        return Result::success(std::move(step));
    }
};

class EvidenceValidator final : public ICompletionValidator {
public:
    CompletionCheckResult validate(const core::TaskSnapshot&, const core::CompleteProposal& proposal) const override {
        if (proposal.evidence_artifacts.empty()) return {CompletionStatus::NeedsMoreWork, "missing sample", {"sample"}, {}};
        return {CompletionStatus::Satisfied, "observed sample", {}, {}};
    }
};

using Trace = std::vector<std::pair<unsigned, unsigned>>;

class TracingHook final : public ILifecycleHook {
public:
    TracingHook(unsigned id, Trace& trace) : id_(id), trace_(trace) {}
    TaskCreatedPatch on_task_created(const core::TaskSnapshot&) override {
        mark(0);
        return {{{"source", "fixture"}}, {}};
    }
    BeforeDecisionPatch before_decision(const core::TaskSnapshot&) override {
        mark(1);
        return {{}, {}, "check freshness"};
    }
    BeforeInferencePatch before_inference(const core::TaskSnapshot&, const model::ModelRequest&) override {
        mark(2);
        model::OutputConstraint constraint;
        constraint.mode = model::OutputConstraintMode::JsonObject;
        return {{}, constraint};
    }
    AfterInferenceOutcome after_inference(const core::TaskSnapshot&, const model::ModelResponse&) override {
        mark(3);
        return {"normalized", {}};
    }
    BeforeActionVerdict before_action(const core::TaskSnapshot&, const tool::ToolCall&,
                                     const std::optional<tool::ConfirmationRecord>&) override {
        mark(4);
        BeforeActionVerdict result;
        result.verdict.kind = id_ == 1 ? tool::GuardVerdictKind::Deny : tool::GuardVerdictKind::Allow;
        if (id_ == 2) result.revised_arguments = core::Value::Object{{"target", "new"}};
        return result;
    }
    AfterActionPatch after_action(const core::TaskSnapshot&, const tool::OperationReceipt&,
                                  const std::optional<tool::ModelToolView>&) override {
        mark(5);
        return {{core::ArtifactId{"audit-note"}}, "partial receipt"};
    }
    std::optional<CompletionCheckResult> before_task_complete(const core::TaskSnapshot&,
                                                             const core::CompleteProposal&) override {
        mark(6);
        return CompletionCheckResult{CompletionStatus::NeedsMoreWork, "verify sample", {"sample"}, {}};
    }
    void on_task_finished(const core::TaskSnapshot&, const std::optional<core::Error>&) override { mark(7); }
private:
    void mark(unsigned point) { trace_.emplace_back(point, id_); }
    unsigned id_;
    Trace& trace_;
};
}  // namespace

CK_TEST(DecisionSeams, StaleResponseAndUncertainReceiptCannotComplete) {
    core::Task task;
    task.task_id = core::TaskId{"t"};
    task.goal_revision = core::GoalRevision{3};
    task.plan_revision = core::PlanRevision{2};
    DecisionInput input{core::TaskSnapshot{task}};
    input.tools = tool::ToolSnapshot::create(core::ToolSnapshotVersion{5}, {}).value();
    input.last_observation.emplace();
    input.last_tool_result.emplace();
    input.last_tool_result->model_view.emplace();
    input.last_tool_result->model_view->rendered_content = "success";
    SamplePolicy sample;
    IDecisionPolicy& policy = sample;
    auto step = policy.decide(input);
    CK_ASSERT_TRUE(step.ok());
    CK_EXPECT_EQ(step.value().kind(), core::DecisionKind::Wait);
    input.model_response.emplace();
    auto& response = *input.model_response;
    response.task_id = task.task_id;
    response.finish_reason = model::FinishReason::Stop;
    response.tool_snapshot_version = input.tools.version();
    auto stale = policy.decide(input);
    CK_ASSERT_TRUE(!stale.ok());
    CK_EXPECT_EQ(stale.error().code, core::ErrorCode::StaleDecision);
    response.goal_revision = task.goal_revision;
    response.tool_snapshot_version = core::ToolSnapshotVersion{4};
    CK_EXPECT_FALSE(policy.decide(input).ok());
    response.tool_snapshot_version = input.tools.version();
    input.last_tool_result->status = tool::ToolInvocationStatus::Executed;
    input.last_tool_result->receipt.emplace().status = core::OperationStatus::Succeeded;
    step = policy.decide(input);
    CK_ASSERT_TRUE(step.ok());
    CK_EXPECT_EQ(step.value().based_on_goal_revision, task.goal_revision);
    CK_EXPECT_EQ(step.value().based_on_plan_revision, task.plan_revision);
    const auto* proposal = std::get_if<core::CompleteProposal>(&step.value().proposal);
    CK_ASSERT_TRUE(proposal);
    EvidenceValidator completion;
    const ICompletionValidator& validator = completion;
    CK_EXPECT_EQ(CompletionCheckResult{}.status, CompletionStatus::Failed);
    const auto incomplete = validator.validate(input.task, *proposal);
    CK_EXPECT_EQ(incomplete.status, CompletionStatus::NeedsMoreWork);
    CK_EXPECT_FALSE(incomplete.missing_evidence.empty());
    input.last_tool_result->receipt->evidence_artifacts = {core::ArtifactId{"sample"}};
    const auto evidenced = policy.decide(input);
    CK_ASSERT_TRUE(evidenced.ok());
    const auto* complete = std::get_if<core::CompleteProposal>(&evidenced.value().proposal);
    CK_ASSERT_TRUE(complete);
    CK_EXPECT_EQ(validator.validate(input.task, *complete).status, CompletionStatus::Satisfied);
}

CK_TEST(DecisionHooks, DefaultsAreNeutral) {
    ILifecycleHook hook;
    const core::TaskSnapshot task{core::Task{}};
    const auto created = hook.on_task_created(task);
    CK_EXPECT_TRUE(created.additional_facts.empty() && created.additional_constraints.empty());
    const auto decision = hook.before_decision(task);
    CK_EXPECT_TRUE(decision.additional_facts.empty() && decision.additional_constraints.empty() && !decision.domain_hint);
    const auto request = hook.before_inference(task, {});
    CK_EXPECT_TRUE(request.additional_messages.empty() && !request.output_constraint);
    const auto response = hook.after_inference(task, {});
    CK_EXPECT_FALSE(response.normalized_text || response.rejection);
    auto action = hook.before_action(task, {}, {});
    CK_EXPECT_EQ(action.verdict.kind, tool::GuardVerdictKind::Abstain);
    CK_EXPECT_FALSE(action.arguments_modified());
    action.revised_arguments = core::Value{};
    CK_EXPECT_TRUE(action.arguments_modified());
    const auto observation = hook.after_action(task, {}, {});
    CK_EXPECT_TRUE(observation.additional_evidence.empty() && !observation.model_summary_hint);
    CK_EXPECT_FALSE(hook.before_task_complete(task, {}));
    hook.on_task_finished(task, {});
}

CK_TEST(DecisionHooks, StaticOrderAndTypedAuthorityAtAllEightBoundaries) {
    Trace trace;
    TracingHook first(1, trace), second(2, trace);
    const std::array<ILifecycleHook*, 2> hooks{&first, &second};
    const core::TaskSnapshot task{core::Task{}};
    for (auto* hook : hooks) CK_EXPECT_FALSE(hook->on_task_created(task).additional_facts.empty());
    for (auto* hook : hooks) CK_EXPECT_TRUE(hook->before_decision(task).domain_hint);
    for (auto* hook : hooks) CK_EXPECT_TRUE(hook->before_inference(task, {}).output_constraint);
    for (auto* hook : hooks) CK_EXPECT_TRUE(hook->after_inference(task, {}).normalized_text);
    tool::ToolCall call;
    call.arguments = core::Value::Object{{"target", "original"}};
    std::vector<tool::GuardVerdict> verdicts;
    for (auto* hook : hooks) {
        const auto patch = hook->before_action(task, call, {});
        CK_EXPECT_EQ(patch.arguments_modified(), hook == &second);
        verdicts.push_back(patch.verdict);
    }
    CK_EXPECT_EQ(call.arguments, core::Value(core::Value::Object{{"target", "original"}}));
    CK_EXPECT_EQ(tool::aggregate_guard_verdicts(true, true, true, verdicts).kind, tool::GuardVerdictKind::Deny);
    // The later Allow and proposed edit alone also require fresh precondition checks.
    CK_EXPECT_EQ(tool::aggregate_guard_verdicts(true, false, true, {verdicts.back()}).kind, tool::GuardVerdictKind::Deny);

    // Independently deliver a late receipt for a previously submitted operation.
    tool::OperationReceipt receipt;
    receipt.status = core::OperationStatus::Unknown;
    receipt.raw_output = "no acknowledgement";
    for (auto* hook : hooks) {
        const auto patch = hook->after_action(task, receipt, {});
        CK_EXPECT_EQ(patch.additional_evidence.size(), 1u);
        CK_EXPECT_EQ(patch.model_summary_hint, "partial receipt");
    }
    CK_EXPECT_EQ(receipt.raw_output, core::Value{"no acknowledgement"});
    CK_EXPECT_EQ(receipt.status, core::OperationStatus::Unknown);
    CK_EXPECT_TRUE(receipt.evidence_artifacts.empty());
    for (auto* hook : hooks) {
        const auto check = hook->before_task_complete(task, {});
        CK_ASSERT_TRUE(check);
        CK_EXPECT_EQ(check->status, CompletionStatus::NeedsMoreWork);
    }
    core::Task finished;
    finished.state = core::TaskState::Failed;
    const core::TaskSnapshot terminal{finished};
    for (auto* hook : hooks) hook->on_task_finished(terminal, core::Error{core::ErrorCode::OutcomeUnknown, "unconfirmed"});
    CK_EXPECT_TRUE(core::is_terminal(terminal.task().state));
    CK_ASSERT_EQ(trace.size(), 16u);
    for (unsigned point = 0; point < 8; ++point) {
        CK_EXPECT_EQ(trace[2 * point], std::make_pair(point, 1u));
        CK_EXPECT_EQ(trace[2 * point + 1], std::make_pair(point, 2u));
    }
}
