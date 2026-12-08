#include <concrete/contracts/core/decision.hpp>
#include <concrete/contracts/core/event.hpp>

#include "ck_test.hpp"

#include <chrono>
#include <optional>
#include <variant>

using namespace concrete::core;
using namespace std::chrono_literals;

CK_TEST(CoreOperation, StatusCertaintyAndRetryMatrix) {
    using S = OperationStatus;
    struct Row { S status; bool terminal; bool certain; bool safe_retry; };
    constexpr Row cases[] = {
        {S::Pending,   false, false, false},
        {S::Accepted,  false, false, false},
        {S::Running,   false, false, false},
        {S::Succeeded, true,  true,  false},
        {S::Failed,    true,  true,  true },
        {S::Cancelled, true,  true,  false},
        {S::TimedOut,  true,  false, true },
        {S::Unknown,   true,  false, false},
    };
    for (const auto& row : cases) {
        CK_EXPECT_EQ(is_terminal(row.status), row.terminal);
        CK_EXPECT_EQ(is_outcome_certain(row.status), row.certain);
        CK_EXPECT_EQ(can_auto_retry(SideEffectClass::ReadOnly, row.status), row.safe_retry);
        CK_EXPECT_EQ(can_auto_retry(SideEffectClass::IdempotentWrite, row.status), row.safe_retry);
        CK_EXPECT_FALSE(can_auto_retry(SideEffectClass::NonIdempotent, row.status));
    }
}

CK_TEST(CoreOperation, SubmittedOperationAndLateReceiptStayCorrelated) {
    CancelSource cancel;
    Operation op;
    CK_EXPECT_EQ(op.side_effect, SideEffectClass::NonIdempotent);
    op.operation_id = OperationId{"read-1"};
    op.task_id = TaskId{"inspect"};
    op.goal_revision = GoalRevision{3};
    op.step_id = StepId{"measure"};
    op.plan_revision = PlanRevision{2};
    op.tool_snapshot_version = ToolSnapshotVersion{7};
    op.kind = OperationKind::ExecuteTool;
    op.capability_id = "read";
    op.arguments = Value::Object{{"channel", 1}};
    op.side_effect = SideEffectClass::ReadOnly;
    op.deadline = Deadline::at(SteadyTimePoint{10ms});
    op.cancel_token = cancel.token();
    const auto submitted = op;
    CK_EXPECT_TRUE(cancel.cancel());
    CK_EXPECT_TRUE(submitted.cancel_token.is_cancelled());
    CK_EXPECT_EQ(submitted.deadline.remaining(SteadyTimePoint{}), 10ms);
    CK_EXPECT_EQ(submitted.tool_snapshot_version, ToolSnapshotVersion{7});
    CK_EXPECT_EQ(submitted.plan_revision, PlanRevision{2});
    Observation obs{submitted.operation_id, submitted.task_id, submitted.goal_revision, submitted.step_id,
                    OperationStatus::Unknown, {}, Error{ErrorCode::OutcomeUnknown, "lost receipt"},
                    {ArtifactId{"audit-record"}}, SystemTimePoint{25ms}, true};
    op.goal_revision = GoalRevision{4};
    CK_EXPECT_EQ(obs.goal_revision, GoalRevision{3});
    CK_EXPECT_EQ(obs.operation_id, OperationId{"read-1"});
    CK_EXPECT_EQ(obs.task_id, TaskId{"inspect"});
    CK_EXPECT_EQ(obs.step_id, StepId{"measure"});
    CK_EXPECT_TRUE(obs.is_late);
    CK_EXPECT_EQ(obs.observed_at, SystemTimePoint{25ms});
    CK_ASSERT_TRUE(obs.error);
    CK_EXPECT_EQ(obs.error->code, ErrorCode::OutcomeUnknown);
    CK_ASSERT_EQ(obs.evidence_artifacts.size(), 1u);
    CK_EXPECT_EQ(obs.evidence_artifacts.front(), ArtifactId{"audit-record"});
    CK_EXPECT_FALSE(can_auto_retry(submitted.side_effect, obs.status));
}

CK_TEST(CoreDecision, NineProposalsRetainStepAndBasis) {
    const InferProposal infer{"resolve goal", Value::Object{{"structured", true}}, "current facts"};
    const ToolCallProposal tool{"read", Value::Object{{"channel", 1}}, ToolSnapshotVersion{5}};
    CK_EXPECT_FALSE(tool.model_call_id || tool.source_inference_operation_id);  // Direct host proposal.
    const WorkflowProposal workflow{"inspect", Value::Array{"sample"}};
    const BatchProposal batch{{tool, workflow}};
    DelegateProposal delegate;
    delegate.goals.push_back({"check sample", {}, {}});
    delegate.target_mode = ExecutionMode::Pipeline;
    delegate.join_policy = JoinPolicy::BestEffort;
    delegate.child_budget.inferences = 2;
    const Deadline deadline = Deadline::at(SteadyTimePoint{100ms});
    struct Row { Decision::Proposal proposal; DecisionKind expected; };
    const Row rows[] = {
        {infer, DecisionKind::Infer}, {tool, DecisionKind::ExecuteTool},
        {workflow, DecisionKind::ExecuteWorkflow}, {batch, DecisionKind::ExecuteBatch},
        {delegate, DecisionKind::Delegate}, {WaitProposal{"ready", deadline}, DecisionKind::Wait},
        {AskUserProposal{"continue?", deadline}, DecisionKind::AskUser},
        {CompleteProposal{true, {ArtifactId{"evidence"}}}, DecisionKind::Complete},
        {FailProposal{{ErrorCode::BudgetExhausted, "step limit"}}, DecisionKind::Fail},
    };
    static_assert(std::variant_size_v<Decision::Proposal> == 9);
    CK_EXPECT_FALSE(Decision{}.based_on_plan_revision);
    for (const auto& row : rows) {
        Decision decision{StepId{"step"}, GoalRevision{8}, PlanRevision{3}, "current facts", row.proposal};
        CK_EXPECT_EQ(decision.kind(), row.expected);
        CK_EXPECT_EQ(decision.step_id, StepId{"step"});
        CK_EXPECT_EQ(decision.based_on_goal_revision, GoalRevision{8});
        CK_EXPECT_EQ(decision.based_on_plan_revision, PlanRevision{3});
        CK_EXPECT_EQ(decision.rationale, "current facts");
    }
    const auto& calls = std::get<BatchProposal>(rows[3].proposal).calls;
    CK_ASSERT_EQ(calls.size(), 2u);
    CK_EXPECT_EQ(std::get<ToolCallProposal>(calls[0]).tool_snapshot_version, ToolSnapshotVersion{5});
    CK_EXPECT_EQ(std::get<WorkflowProposal>(calls[1]).workflow_id, "inspect");
    const auto& children = std::get<DelegateProposal>(rows[4].proposal);
    CK_EXPECT_EQ(children.target_mode, ExecutionMode::Pipeline);
    CK_EXPECT_EQ(children.join_policy, JoinPolicy::BestEffort);
    CK_EXPECT_EQ(children.child_budget.inferences, 2u);
    CK_EXPECT_EQ(std::get<WaitProposal>(rows[5].proposal).deadline.remaining(SteadyTimePoint{}), 100ms);
}

CK_TEST(CoreEvent, StructuredInputAndTypedOperationReceipt) {
    Event input{EventId{"new"}, TaskId{"t"}, SessionId{"s"}, std::nullopt, SystemTimePoint{1ms},
                EventKind::UserInput, EventSource::User, Value::Object{{"answer", "yes"}}};
    CK_EXPECT_FALSE(input.operation_id);
    CK_ASSERT_TRUE(std::holds_alternative<Value>(input.payload));
    CK_EXPECT_EQ(std::get<Value>(input.payload), Value(Value::Object{{"answer", "yes"}}));

    Observation receipt;
    receipt.operation_id = OperationId{"op"};
    receipt.task_id = *input.task_id;
    receipt.step_id = StepId{"check"};
    receipt.goal_revision = GoalRevision{1};
    receipt.status = OperationStatus::Succeeded;
    receipt.output = Value::Object{{"ok", true}};
    receipt.observed_at = SystemTimePoint{2ms};
    receipt.is_late = true;
    Event event{EventId{"receipt"}, receipt.task_id, input.session_id, receipt.operation_id,
                SystemTimePoint{3ms}, EventKind::OperationCompleted, EventSource::Backend, receipt};
    receipt.output = false;
    CK_EXPECT_EQ(event.event_id, EventId{"receipt"});
    CK_EXPECT_EQ(event.kind, EventKind::OperationCompleted);
    CK_EXPECT_EQ(event.source, EventSource::Backend);
    CK_EXPECT_EQ(event.session_id, SessionId{"s"});
    CK_EXPECT_EQ(event.occurred_at, SystemTimePoint{3ms});
    const auto* observation = std::get_if<Observation>(&event.payload);
    CK_ASSERT_TRUE(observation);
    CK_EXPECT_EQ(event.operation_id, observation->operation_id);
    CK_EXPECT_EQ(event.task_id, observation->task_id);
    CK_EXPECT_TRUE(observation->is_late);
    CK_EXPECT_FALSE(observation->error);
    CK_EXPECT_EQ(observation->output, Value(Value::Object{{"ok", true}}));
    CK_EXPECT_EQ(observation->observed_at, SystemTimePoint{2ms});
}

CK_TEST(CoreEvent, OutputDirectivesCarryAddressAndPayload) {
    using K = OutputDirectiveKind;
    struct Row { K kind; Value payload; };
    const Row rows[] = {
        {K::TextDelta, "part"}, {K::FinalResponse, "answer"}, {K::StatusUpdate, "waiting"},
        {K::ProgressUpdate, Value::Object{{"completed", 2}}},
        {K::ConfirmationPrompt, Value::Object{{"prompt_id", "p"}, {"goal_revision", "1"}, {"prompt", "confirm?"}}},
        {K::UserQuestion, "which sample?"}, {K::TaskFinished, Value::Object{{"success", true}}},
    };
    for (const auto& row : rows) {
        OutputDirective directive{row.kind, TaskId{"t"}, SessionId{"s"}, OperationId{"op"}, row.payload};
        CK_EXPECT_EQ(directive.kind, row.kind);
        CK_EXPECT_EQ(directive.task_id, TaskId{"t"});
        CK_EXPECT_EQ(directive.session_id, SessionId{"s"});
        CK_EXPECT_EQ(directive.operation_id, OperationId{"op"});
        CK_EXPECT_EQ(directive.payload, row.payload);
    }
}
