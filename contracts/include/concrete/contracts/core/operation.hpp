#pragma once

#include <concrete/contracts/core/cancel.hpp>
#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/time.hpp>
#include <concrete/contracts/core/value.hpp>

#include <optional>
#include <string>

namespace concrete::core {

enum class OperationKind { Infer, ExecuteTool, ExecuteWorkflow, ExecuteBatch, Delegate, Wait, AskUser };
enum class OperationStatus { Pending, Accepted, Running, Succeeded, Failed, Cancelled, TimedOut, Unknown };
enum class SideEffectClass { ReadOnly, IdempotentWrite, NonIdempotent };

// Terminal for this attempt. Unknown may still require external reconciliation.
constexpr bool is_terminal(OperationStatus status) noexcept {
    return status == OperationStatus::Succeeded || status == OperationStatus::Failed ||
           status == OperationStatus::Cancelled || status == OperationStatus::TimedOut ||
           status == OperationStatus::Unknown;
}

// Cancelled means cancellation was confirmed. A local timeout alone cannot
// establish what happened at the backend.
constexpr bool is_outcome_certain(OperationStatus status) noexcept {
    return status == OperationStatus::Succeeded || status == OperationStatus::Failed ||
           status == OperationStatus::Cancelled;
}

// Eligibility only. A caller must also check error.retryable, current
// authorization, cancellation, deadline and remaining retry budget.
constexpr bool can_auto_retry(SideEffectClass effect, OperationStatus status) noexcept {
    return (effect == SideEffectClass::ReadOnly || effect == SideEffectClass::IdempotentWrite) &&
           (status == OperationStatus::Failed || status == OperationStatus::TimedOut);
}

struct Operation {
    OperationId operation_id;
    TaskId task_id;
    GoalRevision goal_revision;
    StepId step_id;
    std::optional<PlanRevision> plan_revision;
    std::optional<ToolSnapshotVersion> tool_snapshot_version;
    OperationKind kind = OperationKind::Infer;
    std::string capability_id;
    Value arguments;
    SideEffectClass side_effect = SideEffectClass::NonIdempotent;
    Deadline deadline;
    CancelToken cancel_token;
};

struct OperationSummary {
    OperationId operation_id;
    GoalRevision goal_revision;
    StepId step_id;
    OperationKind kind = OperationKind::Infer;
    OperationStatus status = OperationStatus::Pending;
    std::string capability_id;
};

}  // namespace concrete::core
