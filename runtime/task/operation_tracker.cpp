#include <concrete/runtime/task/operation_tracker.hpp>

#include <utility>

namespace concrete::runtime {
using namespace concrete::core;

OperationTracker::OperationTracker(TaskId task_id) : task_id_(std::move(task_id)) {}

Result<void> OperationTracker::register_operation(Operation op, std::optional<std::string> model_call_id,
                                                 std::optional<OperationId> source_inference_op) {
    if (op.operation_id.value.empty() || op.task_id.value.empty() || op.task_id != task_id_) {
        return Result<void>::failure({ErrorCode::InvalidArgument, "Operation needs an ID and its owning task ID"});
    }
    auto id = op.operation_id;
    auto inserted = operations_.try_emplace(std::move(id), TrackedOperation{std::move(op),
        OperationStatus::Pending, std::move(model_call_id), std::move(source_inference_op), {}, {}});
    if (!inserted.second) {
        return Result<void>::failure({ErrorCode::InvalidArgument, "Operation ID already registered"});
    }
    in_flight_.insert(inserted.first->first);
    return Result<void>::success();
}

Result<void> OperationTracker::mark_accepted(const OperationId& id, SystemTimePoint observed_at) {
    auto it = operations_.find(id);
    if (it == operations_.end()) return Result<void>::failure({ErrorCode::NotFound, "Unknown operation ID"});
    auto& tracked = it->second;
    const bool duplicate = tracked.accepted_at.has_value();
    const bool late = tracked.status == OperationStatus::Running || is_terminal(tracked.status);
    audit_.push_back({id, OperationStatus::Accepted, duplicate, late, false, observed_at, {}, {}});
    if (is_terminal(tracked.status) || (late && !duplicate)) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Acceptance arrived after execution"});
    }
    if (!duplicate) {
        tracked.accepted_at = observed_at;
        tracked.status = OperationStatus::Accepted;
    }
    return Result<void>::success();
}

Result<void> OperationTracker::mark_running(const OperationId& id) {
    auto it = operations_.find(id);
    if (it == operations_.end()) return Result<void>::failure({ErrorCode::NotFound, "Unknown operation ID"});
    if (is_terminal(it->second.status)) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Terminal operation cannot run"});
    }
    it->second.status = OperationStatus::Running;
    return Result<void>::success();
}

Result<ReceiptApplyResult> OperationTracker::apply_observation(const Observation& obs,
        GoalRevision current_goal_revision, bool task_is_terminal) {
    using R = Result<ReceiptApplyResult>;
    if (obs.task_id != task_id_) return R::failure({ErrorCode::InvalidArgument, "Receipt for a different task"});
    auto it = operations_.find(obs.operation_id);
    if (it == operations_.end()) return R::failure({ErrorCode::NotFound, "Unknown operation ID"});
    if (!is_terminal(obs.status)) return R::failure({ErrorCode::InvalidArgument, "Expected a terminal receipt"});

    auto& tracked = it->second;
    const bool finished = tracked.has_terminal_receipt();
    const bool reconciled = finished && !is_outcome_certain(tracked.status) && is_outcome_certain(obs.status);
    const bool duplicate = finished && !reconciled;
    const bool late = obs.is_late || task_is_terminal || obs.goal_revision != current_goal_revision ||
                      obs.goal_revision != tracked.operation.goal_revision;
    audit_.push_back({obs.operation_id, obs.status, duplicate, late, reconciled, obs.observed_at, obs.error, obs});
    if (!duplicate) {
        tracked.terminal_observation = obs;
        tracked.terminal_observation->is_late = late;
        tracked.status = obs.status;
        if (!finished) in_flight_.erase(obs.operation_id);
    }
    return R::success({duplicate, late, reconciled, !duplicate && !late});
}

const TrackedOperation* OperationTracker::find(const OperationId& id) const {
    auto it = operations_.find(id);
    return it == operations_.end() ? nullptr : &it->second;
}

std::vector<OperationSummary> OperationTracker::in_flight_summaries() const {
    std::vector<OperationSummary> summaries;
    summaries.reserve(in_flight_.size());
    for (const auto& id : in_flight_) {
        const auto& tracked = *find(id);
        const auto& op = tracked.operation;
        summaries.push_back({op.operation_id, op.goal_revision, op.step_id, op.kind, tracked.status,
                             op.capability_id});
    }
    return summaries;
}

}  // namespace concrete::runtime
