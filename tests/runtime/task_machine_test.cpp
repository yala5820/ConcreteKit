#include <concrete/runtime/task/task_machine.hpp>

#include "ck_test.hpp"

#include <array>
#include <chrono>
#include <limits>
#include <type_traits>
#include <utility>

using namespace concrete::core;
using namespace concrete::runtime;
using namespace std::chrono_literals;

namespace {
constexpr SteadyTimePoint now{10ms};

TaskCreateParams params() {
    TaskCreateParams p;
    p.task_id = TaskId{"inspect"};
    p.session_id = SessionId{"session"};
    p.created_at = now;
    p.goal.objective = "read channel";
    return p;
}

Operation operation(const char* id) {
    Operation op;
    op.operation_id = OperationId{id};
    op.step_id = StepId{"read"};
    op.kind = OperationKind::ExecuteTool;
    return op;
}

Event event(EventKind kind) {
    Event e;
    e.kind = kind;
    return e;
}

Event completion(const Operation& op, OperationStatus status) {
    Event e = event(EventKind::OperationCompleted);
    e.task_id = op.task_id;
    e.operation_id = op.operation_id;
    e.payload = Observation{op.operation_id, op.task_id, op.goal_revision, op.step_id, status, "readout",
                            {}, {ArtifactId{"raw"}}, SystemTimePoint{10ms}, false};
    return e;
}
}  // namespace

CK_TEST(TaskMachine, ValidatesCreationAndNamedTransitions) {
    static_assert(!std::is_copy_constructible_v<TaskMachine> && !std::is_copy_assignable_v<TaskMachine>);
    static_assert(std::is_move_constructible_v<TaskMachine> && std::is_move_assignable_v<TaskMachine>);
    auto p = params();
    p.task_id = {};
    CK_EXPECT_EQ(TaskMachine::create(p).error().code, ErrorCode::InvalidArgument);
    p = params();
    p.session_id = {};
    CK_EXPECT_EQ(TaskMachine::create(p).error().code, ErrorCode::InvalidArgument);
    auto m = TaskMachine::create(params()).value();
    auto initial = m.snapshot(now);
    CK_EXPECT_EQ(initial.task().state, TaskState::Pending);
    CK_EXPECT_EQ(initial.task().goal_revision, GoalRevision{1});
    CK_EXPECT_FALSE(initial.task().allow_cloud_upload);
    CK_EXPECT_FALSE(m.wake(now).ok());
    CK_EXPECT_FALSE(m.resume(now).ok());
    CK_EXPECT_FALSE(m.prepare_operation(operation("no")).ok());
    CK_ASSERT_TRUE(m.start(now).ok());
    CK_ASSERT_TRUE(m.enter_waiting(now).ok());
    CK_EXPECT_FALSE(m.start(now).ok());
    CK_EXPECT_FALSE(m.resume(now).ok());
    CK_EXPECT_FALSE(m.prepare_operation(operation("no")).ok());
    CK_ASSERT_TRUE(m.wake(now).ok());
    CK_ASSERT_TRUE(m.suspend(now).ok());
    CK_EXPECT_FALSE(m.start(now).ok());
    CK_EXPECT_FALSE(m.wake(now).ok());
    CK_EXPECT_FALSE(m.prepare_operation(operation("no")).ok());
    CK_ASSERT_TRUE(m.resume(now).ok());
    CK_ASSERT_TRUE(m.complete(now).ok());
    CK_EXPECT_FALSE(m.prepare_operation(operation("no")).ok());
}

CK_TEST(TaskMachine, All49TransitionsAndTerminalMetadata) {
    using S = TaskState;
    constexpr std::array states{S::Pending, S::Running, S::Waiting, S::Suspended, S::Completed, S::Failed, S::Cancelled};
    for (auto from : states) {
        for (auto to : states) {
            auto m = TaskMachine::create(params()).value();
            if (from != S::Pending) {
                CK_ASSERT_TRUE(m.start(now).ok());
                if (from != S::Running) CK_ASSERT_TRUE(m.transition_to(from, now).ok());
            }
            const auto result = m.transition_to(to, now + 1ms);
            const bool allowed = can_transition(from, to);
            CK_EXPECT_EQ(result.ok(), allowed);
            if (!result.ok()) CK_EXPECT_EQ(result.error().code, ErrorCode::IllegalStateTransition);
            const auto snap = m.snapshot(now + 1ms);
            CK_EXPECT_EQ(snap.task().state, allowed ? to : from);
            CK_EXPECT_EQ(m.cancel_token().is_cancelled(), m.state() == S::Cancelled);
            CK_EXPECT_EQ(snap.task().cancel_reason.has_value(), m.state() == S::Cancelled);
            CK_EXPECT_EQ(snap.task().terminal_error.has_value(), m.state() == S::Failed);
        }
    }
    auto m = TaskMachine::create(params()).value();
    CK_ASSERT_TRUE(m.start(now).ok());
    CK_ASSERT_TRUE(m.fail({ErrorCode::BackendError, "unreachable", "reader", true}, now + 2ms).ok());
    CK_EXPECT_FALSE(m.cancel(CancelReason::TimedOut, now + 5ms).ok());
    CK_EXPECT_FALSE(m.fail({ErrorCode::Timeout, "replacement"}, now + 5ms).ok());
    CK_EXPECT_FALSE(m.update_goal({}, {}, now).ok());
    const auto snap = m.snapshot(now + 1h);
    CK_ASSERT_TRUE(snap.task().terminal_error);
    CK_EXPECT_EQ(snap.task().terminal_error->code, ErrorCode::BackendError);
    CK_EXPECT_EQ(snap.task().terminal_error->message, "unreachable");
    CK_EXPECT_EQ(snap.task().terminal_error->source, "reader");
    CK_EXPECT_TRUE(snap.task().terminal_error->retryable);
    CK_EXPECT_EQ(snap.task().usage.elapsed, 2ms);
}

CK_TEST(TaskMachine, GoalUpdatesRotateOnlyTheOldGenerationAndKeepFacts) {
    auto p = params();
    p.initial_facts.emplace("measured", true);
    auto m = TaskMachine::create(p).value();
    m.set_plan_revision(PlanRevision{3});
    CK_ASSERT_TRUE(m.start(now).ok());
    auto op = operation("old");
    op.task_id = TaskId{"unbound"};
    op.goal_revision = GoalRevision{99};
    op.plan_revision = PlanRevision{99};
    op.tool_snapshot_version = ToolSnapshotVersion{5};
    const auto old = m.prepare_operation(op, "call", OperationId{"infer"}).value();
    CK_EXPECT_EQ(old.task_id, p.task_id);
    CK_EXPECT_EQ(old.goal_revision, GoalRevision{1});
    CK_EXPECT_EQ(old.plan_revision, PlanRevision{3});
    CK_EXPECT_EQ(old.tool_snapshot_version, ToolSnapshotVersion{5});
    CK_EXPECT_EQ(m.operations().find(old.operation_id)->model_call_id, "call");
    CK_EXPECT_FALSE(m.prepare_operation(op).ok());
    CK_ASSERT_TRUE(m.enter_waiting(now).ok());
    TaskGoal revised{"recheck", 2, true};
    CK_EXPECT_EQ(m.update_goal(revised, GoalRevision{2}, now).error().code, ErrorCode::VersionMismatch);
    const auto unchanged = m.snapshot(now);
    CK_EXPECT_EQ(unchanged.task().goal.objective, p.goal.objective);
    CK_EXPECT_EQ(unchanged.task().goal_revision, GoalRevision{1});
    CK_EXPECT_EQ(unchanged.task().state, TaskState::Waiting);
    CK_EXPECT_FALSE(old.cancel_token.is_cancelled());
    CK_EXPECT_EQ(m.update_goal(revised, GoalRevision{1}, now).value(), GoalRevision{2});
    CK_EXPECT_EQ(old.cancel_token.reason(), CancelReason::SupersededByGoalUpdate);
    CK_EXPECT_FALSE(m.cancel_token().is_cancelled());
    CK_EXPECT_EQ(m.state(), TaskState::Running);
    const auto current = m.prepare_operation(operation("new")).value();
    CK_EXPECT_EQ(current.goal_revision, GoalRevision{2});
    CK_EXPECT_FALSE(current.cancel_token.is_cancelled());
    CK_ASSERT_TRUE(m.suspend(now).ok());
    CK_EXPECT_EQ(m.update_goal(revised, {}, now).value(), GoalRevision{3});
    CK_EXPECT_EQ(m.state(), TaskState::Suspended);
    CK_EXPECT_EQ(current.cancel_token.reason(), CancelReason::SupersededByGoalUpdate);
    auto snap = m.snapshot(now);
    CK_EXPECT_EQ(snap.task().goal.constraints, Value{2});
    CK_EXPECT_EQ(snap.task().facts.at("measured"), Value{true});
    CK_EXPECT_EQ(snap.task().in_flight.size(), 2u);
}

CK_TEST(TaskMachine, TaskCancellationReachesChildTasksAndSubmittedOperations) {
    auto parent = TaskMachine::create(params()).value();
    auto p = params();
    p.task_id = TaskId{"child"};
    p.parent_task_id = TaskId{"inspect"};
    p.parent_cancel = parent.cancel_token();
    auto child = TaskMachine::create(p).value();
    CK_ASSERT_TRUE(parent.start(now).ok());
    CK_ASSERT_TRUE(child.start(now).ok());
    const auto parent_op = parent.prepare_operation(operation("parent-op")).value();
    const auto child_op = child.prepare_operation(operation("child-op")).value();
    CK_ASSERT_TRUE(parent.cancel(CancelReason::SystemShutdown, now).ok());
    CK_EXPECT_EQ(parent.cancel_token().reason(), CancelReason::SystemShutdown);
    CK_EXPECT_EQ(parent_op.cancel_token.reason(), CancelReason::ParentCancelled);
    CK_EXPECT_EQ(child.cancel_token().reason(), CancelReason::ParentCancelled);
    CK_EXPECT_EQ(child_op.cancel_token.reason(), CancelReason::ParentCancelled);
    CK_EXPECT_EQ(child.allow_advance(now).cancel_reason, CancelReason::ParentCancelled);
    CK_EXPECT_EQ(child.prepare_operation(operation("new")).error().code, ErrorCode::Cancelled);
    CK_EXPECT_FALSE(parent.cancel(CancelReason::UserRequested, now).ok());
    auto snap = parent.snapshot(now);
    CK_EXPECT_EQ(snap.task().cancel_reason, CancelReason::SystemShutdown);
    CK_EXPECT_EQ(snap.task().in_flight.size(), 1u);  // Cancellation alone never confirms the backend outcome.
}

CK_TEST(TaskMachine, ValidatesDecisionBasisAndEveryModelCallInBatch) {
    auto m = TaskMachine::create(params()).value();
    Decision d;
    CK_EXPECT_EQ(m.validate_decision(d).error().code, ErrorCode::StaleDecision);
    d.based_on_goal_revision = GoalRevision{1};
    d.based_on_plan_revision = PlanRevision{3};
    CK_EXPECT_TRUE(m.validate_decision(d).ok());
    m.set_plan_revision(PlanRevision{4});
    CK_EXPECT_EQ(m.validate_decision(d).error().code, ErrorCode::StaleDecision);
    d.based_on_plan_revision.reset();
    CK_EXPECT_TRUE(m.validate_decision(d).ok());
    d.based_on_plan_revision = PlanRevision{4};
    ToolCallProposal tool;
    d.proposal = tool;
    CK_EXPECT_TRUE(m.validate_decision(d).ok());  // Direct host proposal.
    tool.tool_snapshot_version = ToolSnapshotVersion{5};
    d.proposal = tool;
    CK_EXPECT_EQ(m.validate_decision(d).error().code, ErrorCode::VersionMismatch);
    m.set_active_tool_snapshot(ToolSnapshotVersion{5});
    for (bool batch : {false, true}) {
        auto check = [&](const ToolCallProposal& call) {
            if (batch) d.proposal = BatchProposal{{InferProposal{}, ToolCallProposal{}, WorkflowProposal{}, call}};
            else d.proposal = call;
            return m.validate_decision(d);
        };
        tool.tool_snapshot_version = ToolSnapshotVersion{4};
        CK_EXPECT_EQ(check(tool).error().code, ErrorCode::VersionMismatch);
        tool.tool_snapshot_version.reset();
        tool.model_call_id = "call";
        CK_EXPECT_EQ(check(tool).error().code, ErrorCode::VersionMismatch);
        tool.model_call_id.reset();
        tool.source_inference_operation_id = OperationId{"infer"};
        CK_EXPECT_EQ(check(tool).error().code, ErrorCode::VersionMismatch);
        tool.tool_snapshot_version = ToolSnapshotVersion{5};
        CK_EXPECT_TRUE(check(tool).ok());
    }
    CK_ASSERT_TRUE(m.update_goal({}, {}, now).ok());
    CK_EXPECT_EQ(m.validate_decision(d).error().code, ErrorCode::StaleDecision);
}

CK_TEST(TaskMachine, OnlyFreshReceiptsWakeWaitersAndDuplicatesDoNotRepeatAWake) {
    auto m = TaskMachine::create(params()).value();
    CK_ASSERT_TRUE(m.start(now).ok());
    const auto old = m.prepare_operation(operation("old")).value();
    const auto mislabeled = m.prepare_operation(operation("mislabeled")).value();
    CK_ASSERT_TRUE(m.update_goal({}, {}, now).ok());
    const auto op = m.prepare_operation(operation("current")).value();
    const auto premarked = m.prepare_operation(operation("already-late")).value();
    CK_ASSERT_TRUE(m.enter_waiting(now).ok());
    auto old_event = completion(old, OperationStatus::TimedOut);
    auto result = m.apply_event(old_event, now).value();
    CK_ASSERT_TRUE(result.receipt_result);
    CK_EXPECT_TRUE(result.receipt_result->is_late);
    CK_EXPECT_FALSE(result.can_advance || result.state_changed);
    result = m.apply_event(completion(old, OperationStatus::Succeeded), now).value();
    CK_EXPECT_TRUE(result.receipt_result->is_reconciliation && result.receipt_result->is_late);
    CK_EXPECT_FALSE(result.can_advance || result.state_changed);
    auto wrong_revision = completion(mislabeled, OperationStatus::Succeeded);
    std::get<Observation>(wrong_revision.payload).goal_revision = op.goal_revision;
    CK_EXPECT_TRUE(m.apply_event(wrong_revision, now).value().receipt_result->is_late);
    auto marked_late = completion(premarked, OperationStatus::Succeeded);
    std::get<Observation>(marked_late.payload).is_late = true;
    CK_EXPECT_FALSE(m.apply_event(marked_late, now).value().can_advance);
    CK_EXPECT_EQ(m.state(), TaskState::Waiting);

    auto accepted = event(EventKind::OperationAccepted);
    accepted.operation_id = op.operation_id;
    accepted.occurred_at = SystemTimePoint{5ms};
    CK_EXPECT_FALSE(m.apply_event(accepted, now).value().can_advance);
    auto snap = m.snapshot(now);
    CK_ASSERT_EQ(snap.task().in_flight.size(), 1u);
    CK_EXPECT_EQ(snap.task().in_flight[0].status, OperationStatus::Accepted);
    accepted.kind = EventKind::OperationProgress;
    CK_EXPECT_FALSE(m.apply_event(accepted, now).value().can_advance);
    snap = m.snapshot(now);
    CK_EXPECT_EQ(snap.task().in_flight[0].status, OperationStatus::Running);
    const auto fresh = completion(op, OperationStatus::Succeeded);
    result = m.apply_event(fresh, now).value();
    CK_EXPECT_TRUE(result.can_advance && result.state_changed);
    CK_ASSERT_TRUE(m.enter_waiting(now).ok());
    result = m.apply_event(fresh, now).value();
    CK_EXPECT_TRUE(result.receipt_result->is_duplicate);
    CK_EXPECT_FALSE(result.can_advance || result.state_changed);
    snap = m.snapshot(now);
    CK_EXPECT_EQ(snap.task().state, TaskState::Waiting);
    CK_EXPECT_TRUE(snap.task().in_flight.empty());
    CK_ASSERT_TRUE(snap.task().last_observation);
    CK_EXPECT_EQ(snap.task().last_observation->operation_id, op.operation_id);
    CK_EXPECT_FALSE(snap.task().last_observation->is_late);
}

CK_TEST(TaskMachine, ReceiptsAreAuditedInEveryTerminalStateAndWhileSuspended) {
    for (auto state : {TaskState::Completed, TaskState::Failed, TaskState::Cancelled, TaskState::Suspended}) {
        auto m = TaskMachine::create(params()).value();
        CK_ASSERT_TRUE(m.start(now).ok());
        const auto op = m.prepare_operation(operation("verify")).value();
        CK_ASSERT_TRUE(m.transition_to(state, now).ok());
        const bool terminal = is_terminal(state);
        for (auto status : {OperationStatus::Unknown, OperationStatus::Succeeded, OperationStatus::Succeeded}) {
            auto result = m.apply_event(completion(op, status), now + 1ms).value();
            CK_EXPECT_FALSE(result.can_advance || result.state_changed);
            CK_EXPECT_EQ(result.receipt_result->is_late, terminal);
            CK_EXPECT_EQ(m.state(), state);
            const auto snap = m.snapshot(now);
            CK_EXPECT_TRUE(snap.task().in_flight.empty());
            CK_ASSERT_TRUE(snap.task().last_observation);
            CK_EXPECT_EQ(snap.task().last_observation->status, status);
            CK_EXPECT_EQ(snap.task().last_observation->is_late, terminal);
        }
        const auto& log = m.operations().audit_log();
        CK_ASSERT_EQ(log.size(), 3u);
        CK_EXPECT_TRUE(log[1].is_reconciliation);
        CK_EXPECT_TRUE(log[2].is_duplicate);
        CK_EXPECT_EQ(log[2].is_late, terminal);
        if (terminal) {
            for (auto kind : {EventKind::OperationAccepted, EventKind::OperationProgress, EventKind::TaskSubmitted,
                    EventKind::GoalUpdated, EventKind::UserInput, EventKind::UserConfirmation, EventKind::TimerFired,
                    EventKind::SubtaskCompleted, EventKind::ExternalSignal, EventKind::CancelRequested,
                    EventKind::SuspendRequested, EventKind::ResumeRequested}) {
                const auto ignored = m.apply_event(event(kind), now).value();
                CK_EXPECT_FALSE(ignored.can_advance || ignored.state_changed);
                CK_EXPECT_EQ(m.state(), state);
            }
            CK_EXPECT_EQ(log.size(), 3u);
        }
    }
}

CK_TEST(TaskMachine, HandlesControlEventsAndRejectsMisdirectedOrMalformedReceipts) {
    auto m = TaskMachine::create(params()).value();
    auto signal = event(EventKind::TaskSubmitted);
    signal.task_id = TaskId{"different"};
    CK_EXPECT_EQ(m.apply_event(signal, now).error().code, ErrorCode::InvalidArgument);
    signal.task_id.reset();
    auto started = m.apply_event(signal, now).value();
    CK_EXPECT_TRUE(started.state_changed && started.can_advance);
    auto op = m.prepare_operation(operation("pending")).value();
    for (auto kind : {EventKind::OperationCompleted, EventKind::OperationAccepted, EventKind::OperationProgress}) {
        CK_EXPECT_EQ(m.apply_event(event(kind), now).error().code, ErrorCode::InvalidArgument);
    }
    signal = completion(op, OperationStatus::Succeeded);
    signal.operation_id = OperationId{"different"};
    CK_EXPECT_EQ(m.apply_event(signal, now).error().code, ErrorCode::InvalidArgument);
    CK_EXPECT_TRUE(m.operations().audit_log().empty());
    CK_EXPECT_TRUE(m.operations().has_in_flight());
    for (auto kind : {EventKind::UserInput, EventKind::UserConfirmation, EventKind::SubtaskCompleted,
                      EventKind::ExternalSignal, EventKind::TimerFired}) {
        CK_ASSERT_TRUE(m.enter_waiting(now).ok());
        auto woken = m.apply_event(event(kind), now).value();
        CK_EXPECT_TRUE(woken.can_advance && woken.state_changed);
        CK_EXPECT_EQ(m.state(), TaskState::Running);
        auto suspended = m.apply_event(event(EventKind::SuspendRequested), now).value();
        CK_EXPECT_TRUE(suspended.state_changed);
        CK_EXPECT_FALSE(suspended.can_advance);
        auto ignored = m.apply_event(event(kind), now).value();
        CK_EXPECT_FALSE(ignored.can_advance || ignored.state_changed);
        auto resumed = m.apply_event(event(EventKind::ResumeRequested), now).value();
        CK_EXPECT_TRUE(resumed.can_advance && resumed.state_changed);
    }
    CK_EXPECT_TRUE(m.apply_event(event(EventKind::GoalUpdated), now).value().can_advance);
    auto cancelled = m.apply_event(event(EventKind::CancelRequested), now).value();
    CK_EXPECT_TRUE(cancelled.state_changed);
    CK_EXPECT_FALSE(cancelled.can_advance);
    CK_EXPECT_EQ(m.cancel_token().reason(), CancelReason::UserRequested);
}

CK_TEST(TaskMachine, SnapshotOwnsFactsInFlightUsageGoalAndReceiptAcrossChanges) {
    auto p = params();
    p.mode = ExecutionMode::Pipeline;
    p.priority = TaskPriority::Critical;
    p.allow_cloud_upload = true;
    p.parent_task_id = TaskId{"parent"};
    p.initial_facts = {{"sensor", Value::Object{{"readout", 1}}}};
    p.budget.total_time = 20ms;
    p.budget.total_tokens = 12;
    auto m = TaskMachine::create(p).value();
    CK_ASSERT_TRUE(m.start(now).ok());
    auto first = m.prepare_operation(operation("first")).value();
    CK_ASSERT_TRUE(m.apply_event(completion(first, OperationStatus::Succeeded), now).ok());
    auto second = m.prepare_operation(operation("second")).value();
    m.record_step();
    m.record_inference(3, 4);
    m.record_retry();
    m.record_subtask_spawned();
    const auto snap = m.snapshot(now + 10ms);
    m.set_fact("sensor", "updated");
    CK_ASSERT_TRUE(m.apply_event(completion(second, OperationStatus::Failed), now).ok());
    CK_ASSERT_TRUE(m.update_goal({}, {}, now).ok());
    m.record_step();
    m.record_inference(2, 3);
    CK_EXPECT_TRUE(m.allow_advance(now + 20ms).allowed);
    auto stop = m.allow_advance(now + 21ms);
    CK_EXPECT_EQ(stop.stop_error->code, ErrorCode::BudgetExhausted);
    const auto current = m.snapshot(now + 21ms);
    CK_EXPECT_EQ(current.task().facts.at("sensor"), Value{"updated"});
    CK_EXPECT_EQ(current.task().last_observation->operation_id, second.operation_id);
    CK_EXPECT_TRUE(current.task().in_flight.empty());
    const auto& frozen = snap.task();
    CK_EXPECT_EQ(frozen.facts, p.initial_facts);
    CK_EXPECT_EQ(frozen.mode, p.mode);
    CK_EXPECT_EQ(frozen.priority, p.priority);
    CK_EXPECT_EQ(frozen.parent_task_id, p.parent_task_id);
    CK_EXPECT_TRUE(frozen.allow_cloud_upload);
    CK_EXPECT_EQ(frozen.goal.objective, p.goal.objective);
    CK_EXPECT_EQ(frozen.goal_revision, GoalRevision{1});
    CK_EXPECT_EQ(frozen.last_observation->operation_id, first.operation_id);
    CK_ASSERT_EQ(frozen.in_flight.size(), 1u);
    CK_EXPECT_EQ(frozen.in_flight[0].operation_id, second.operation_id);
    CK_EXPECT_EQ(frozen.usage.steps, 1u);
    CK_EXPECT_EQ(frozen.usage.inferences, 1u);
    CK_EXPECT_EQ(frozen.usage.input_tokens, 3u);
    CK_EXPECT_EQ(frozen.usage.output_tokens, 4u);
    CK_EXPECT_EQ(frozen.usage.retries, 1u);
    CK_EXPECT_EQ(frozen.usage.subtasks, 1u);
    CK_EXPECT_EQ(frozen.usage.elapsed, 10ms);
    CK_EXPECT_EQ(snap.remaining_budget().total_time, 10ms);
    CK_EXPECT_EQ(snap.remaining_budget().total_tokens, 5u);
}

CK_TEST(TaskMachine, CountsNoProgressAndTokenOverflowCannotRestoreBudget) {
    auto p = params();
    p.control_policy = {1, 1};
    p.budget.input_tokens = std::numeric_limits<std::uint64_t>::max();
    auto m = TaskMachine::create(p).value();
    CK_ASSERT_TRUE(m.start(now).ok());
    m.record_action_fingerprint("tool-A");
    CK_EXPECT_FALSE(m.allow_advance(now).allowed);
    m.record_progress();
    CK_EXPECT_TRUE(m.allow_advance(now).allowed);
    m.record_decision_rejection();
    CK_EXPECT_FALSE(m.allow_advance(now).allowed);
    m.record_progress();
    m.record_inference(*p.budget.input_tokens, 0);
    CK_EXPECT_TRUE(m.allow_advance(now).allowed);
    m.record_inference(1, 0);
    CK_EXPECT_EQ(m.allow_advance(now).stop_error->code, ErrorCode::BudgetExhausted);
    const auto snap = m.snapshot(now);
    CK_EXPECT_EQ(snap.task().usage.input_tokens, *p.budget.input_tokens);
}

CK_TEST(TaskMachine, SnapshotAndOperationTokenSurviveOwnerMoveAndDestruction) {
    CancelToken dispatched;
    const auto snapshot = [&] {
        auto m = TaskMachine::create(params()).value();
        CK_EXPECT_TRUE(m.start(now).ok());
        dispatched = m.prepare_operation(operation("read")).value().cancel_token;
        auto moved = std::move(m);
        auto before_cancel = moved.snapshot(now);
        CK_EXPECT_TRUE(moved.cancel(CancelReason::UserRequested, now).ok());
        return before_cancel;
    }();
    CK_EXPECT_EQ(dispatched.reason(), CancelReason::ParentCancelled);
    CK_EXPECT_EQ(snapshot.task().state, TaskState::Running);
    CK_EXPECT_FALSE(snapshot.task().cancel_reason);
    CK_ASSERT_EQ(snapshot.task().in_flight.size(), 1u);
    CK_EXPECT_EQ(snapshot.task().in_flight.front().operation_id, OperationId{"read"});
}
