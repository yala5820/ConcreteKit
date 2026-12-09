#include <concrete/runtime/task/operation_tracker.hpp>

#include "ck_test.hpp"

#include <chrono>

using namespace concrete::core;
using namespace concrete::runtime;
using namespace std::chrono_literals;

namespace {
Operation make_operation(const char* id) {
    Operation op;
    op.operation_id = OperationId{id};
    op.task_id = TaskId{"task"};
    op.goal_revision = GoalRevision{1};
    op.kind = OperationKind::ExecuteTool;
    op.step_id = StepId{"parallel"};
    op.capability_id = "read";
    op.arguments = Value::Object{{"channel", 1}};
    return op;
}

Observation receipt(const Operation& op, OperationStatus status) {
    return {op.operation_id, op.task_id, op.goal_revision, op.step_id, status, "sample", {},
            {ArtifactId{"evidence"}}, SystemTimePoint{27ms}, false};
}
}  // namespace

CK_TEST(OperationTracker, RegistersUniqueOperationsAndValidatesReceiptEnvelopes) {
    OperationTracker tracker{TaskId{"task"}};
    auto op = make_operation("one");
    const auto id = op.operation_id;
    CK_EXPECT_FALSE(tracker.has_in_flight());
    CK_EXPECT_FALSE(tracker.register_operation(make_operation("")).ok());
    op.task_id = TaskId{"other"};
    CK_EXPECT_FALSE(tracker.register_operation(op).ok());
    op.task_id = TaskId{"task"};
    CK_ASSERT_TRUE(tracker.register_operation(op, "call-1", OperationId{"infer"}).ok());
    CK_EXPECT_FALSE(tracker.register_operation(op, "call-2").ok());
    const auto* tracked = tracker.find(id);
    CK_ASSERT_TRUE(tracked);
    CK_EXPECT_EQ(tracked->model_call_id, "call-1");
    CK_EXPECT_EQ(tracked->source_inference_operation_id, OperationId{"infer"});
    CK_EXPECT_EQ(tracked->status, OperationStatus::Pending);
    CK_EXPECT_FALSE(tracked->has_terminal_receipt());
    CK_EXPECT_TRUE(tracker.has_in_flight());

    auto obs = receipt(op, OperationStatus::Succeeded);
    obs.task_id = TaskId{"other"};
    CK_EXPECT_EQ(tracker.apply_observation(obs, op.goal_revision, false).error().code, ErrorCode::InvalidArgument);
    obs.task_id = op.task_id;
    obs.operation_id = OperationId{"missing"};
    CK_EXPECT_EQ(tracker.apply_observation(obs, op.goal_revision, false).error().code, ErrorCode::NotFound);
    CK_EXPECT_FALSE(tracker.find(obs.operation_id));
    CK_EXPECT_EQ(tracker.mark_accepted(obs.operation_id, {}).error().code, ErrorCode::NotFound);
    CK_EXPECT_EQ(tracker.mark_running(obs.operation_id).error().code, ErrorCode::NotFound);
    obs.operation_id = id;
    for (auto status : {OperationStatus::Pending, OperationStatus::Accepted, OperationStatus::Running}) {
        obs.status = status;
        CK_EXPECT_EQ(tracker.apply_observation(obs, op.goal_revision, false).error().code, ErrorCode::InvalidArgument);
    }
    CK_EXPECT_TRUE(tracker.audit_log().empty());
    CK_EXPECT_EQ(tracked->status, OperationStatus::Pending);
}

CK_TEST(OperationTracker, ReverseDeliveryPairsIdenticalCallsAndDuplicatesKeepOriginalEvidence) {
    OperationTracker tracker{TaskId{"task"}};
    const auto first = make_operation("one");
    const auto second = make_operation("two");
    const auto id = first.operation_id;
    CK_ASSERT_TRUE(tracker.register_operation(first, "call-A", OperationId{"infer"}).ok());
    CK_ASSERT_TRUE(tracker.register_operation(second, "call-B", OperationId{"infer"}).ok());
    CK_ASSERT_TRUE(tracker.mark_accepted(id, SystemTimePoint{10ms}).ok());
    CK_ASSERT_TRUE(tracker.mark_accepted(id, SystemTimePoint{11ms}).ok());
    CK_ASSERT_EQ(tracker.audit_log().size(), 2u);
    CK_EXPECT_FALSE(tracker.audit_log()[0].is_duplicate);
    CK_EXPECT_TRUE(tracker.audit_log()[1].is_duplicate);
    CK_EXPECT_EQ(tracker.audit_log()[0].observed_at, SystemTimePoint{10ms});
    CK_ASSERT_TRUE(tracker.mark_running(id).ok());
    CK_ASSERT_TRUE(tracker.mark_accepted(id, SystemTimePoint{12ms}).ok());
    CK_EXPECT_TRUE(tracker.audit_log().back().is_duplicate);
    CK_EXPECT_EQ(tracker.find(id)->accepted_at, SystemTimePoint{10ms});
    auto obs = receipt(second, OperationStatus::Succeeded);  // Synchronous completion, before Accepted.
    auto applied = tracker.apply_observation(obs, second.goal_revision, false);
    CK_ASSERT_TRUE(applied.ok());
    CK_EXPECT_TRUE(applied.value().should_advance_task);
    CK_EXPECT_EQ(tracker.find(second.operation_id)->model_call_id, "call-B");
    auto active = tracker.in_flight_summaries();
    CK_ASSERT_EQ(active.size(), 1u);
    CK_EXPECT_EQ(active[0].operation_id, id);
    CK_EXPECT_EQ(active[0].goal_revision, first.goal_revision);
    CK_EXPECT_EQ(active[0].step_id, first.step_id);
    CK_EXPECT_EQ(active[0].kind, first.kind);
    CK_EXPECT_EQ(active[0].capability_id, first.capability_id);
    CK_EXPECT_EQ(active[0].status, OperationStatus::Running);
    auto accepted = tracker.mark_accepted(second.operation_id, {});
    CK_EXPECT_EQ(accepted.error().code, ErrorCode::IllegalStateTransition);
    CK_EXPECT_EQ(tracker.mark_running(second.operation_id).error().code, ErrorCode::IllegalStateTransition);

    obs.status = OperationStatus::Failed;
    obs.error = Error{ErrorCode::BackendError, "conflicting redelivery"};
    obs.output = "different";
    applied = tracker.apply_observation(obs, GoalRevision{2}, true);
    CK_ASSERT_TRUE(applied.ok());
    CK_EXPECT_TRUE(applied.value().is_duplicate);
    CK_EXPECT_TRUE(applied.value().is_late);
    CK_EXPECT_FALSE(applied.value().should_advance_task);
    const auto& entry = tracker.audit_log().back();
    CK_EXPECT_EQ(entry.status, OperationStatus::Failed);
    CK_ASSERT_TRUE(entry.error && entry.observation);
    CK_EXPECT_EQ(entry.error->message, obs.error->message);
    CK_EXPECT_EQ(entry.observation->output, Value{"different"});
    const auto& authoritative = *tracker.find(second.operation_id)->terminal_observation;
    CK_EXPECT_EQ(authoritative.status, OperationStatus::Succeeded);
    CK_EXPECT_EQ(authoritative.output, Value{"sample"});
    CK_EXPECT_EQ(authoritative.evidence_artifacts, obs.evidence_artifacts);
    CK_ASSERT_TRUE(tracker.apply_observation(receipt(first, OperationStatus::Cancelled), first.goal_revision, false).ok());
    CK_EXPECT_FALSE(tracker.has_in_flight());
    CK_EXPECT_TRUE(tracker.in_flight_summaries().empty());
}

CK_TEST(OperationTracker, UncertainOutcomesAcceptOneDefinitiveReconciliation) {
    for (auto uncertain : {OperationStatus::Unknown, OperationStatus::TimedOut}) {
        for (auto final : {OperationStatus::Succeeded, OperationStatus::Failed, OperationStatus::Cancelled}) {
            for (bool late : {false, true}) {
                OperationTracker tracker{TaskId{"task"}};
                auto op = make_operation("verify");
                CK_ASSERT_TRUE(tracker.register_operation(op).ok());
                CK_ASSERT_TRUE(tracker.mark_running(op.operation_id).ok());
                auto obs = receipt(op, uncertain);
                obs.error = Error{ErrorCode::OutcomeUnknown, "awaiting verification"};
                CK_ASSERT_TRUE(tracker.apply_observation(obs, op.goal_revision, false).value().should_advance_task);
                CK_EXPECT_FALSE(tracker.has_in_flight());
                auto repeated = tracker.apply_observation(obs, op.goal_revision, false);
                CK_EXPECT_TRUE(repeated.value().is_duplicate);
                CK_EXPECT_FALSE(repeated.value().should_advance_task);
                obs.status = final;
                obs.error.reset();
                obs.observed_at += 1s;
                auto verified = tracker.apply_observation(obs, op.goal_revision, late);
                CK_ASSERT_TRUE(verified.ok());
                CK_EXPECT_TRUE(verified.value().is_reconciliation);
                CK_EXPECT_EQ(verified.value().is_late, late);
                CK_EXPECT_FALSE(verified.value().is_duplicate);
                CK_EXPECT_EQ(verified.value().should_advance_task, !late);
                CK_EXPECT_EQ(tracker.find(op.operation_id)->terminal_observation->status, final);
                CK_ASSERT_EQ(tracker.audit_log().size(), 3u);
                CK_EXPECT_EQ(tracker.audit_log()[0].status, uncertain);
                CK_EXPECT_TRUE(tracker.audit_log()[0].error);
                CK_EXPECT_EQ(tracker.audit_log()[2].observed_at, obs.observed_at);
                CK_EXPECT_TRUE(tracker.audit_log()[2].is_reconciliation);
                CK_EXPECT_TRUE(tracker.apply_observation(obs, op.goal_revision, false).value().is_duplicate);
            }
        }
    }
}
