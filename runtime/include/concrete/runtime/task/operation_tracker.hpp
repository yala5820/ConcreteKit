#pragma once

#include <concrete/contracts/core/observation.hpp>
#include <concrete/contracts/core/result.hpp>

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace concrete::runtime {

struct TrackedOperation {
    core::Operation operation;
    core::OperationStatus status = core::OperationStatus::Pending;
    std::optional<std::string> model_call_id;
    std::optional<core::OperationId> source_inference_operation_id;
    std::optional<core::Observation> terminal_observation;
    std::optional<core::SystemTimePoint> accepted_at;

    bool has_terminal_receipt() const noexcept { return terminal_observation.has_value(); }
};

struct OperationAuditEntry {
    core::OperationId operation_id;
    core::OperationStatus status;
    bool is_duplicate;
    bool is_late;
    bool is_reconciliation;
    core::SystemTimePoint observed_at;
    std::optional<core::Error> error;
    // Preserve the delivered evidence even if it conflicts with an earlier receipt.
    std::optional<core::Observation> observation;
};

struct ReceiptApplyResult {
    bool is_duplicate;
    bool is_late;
    bool is_reconciliation;
    bool should_advance_task;
};

class OperationTracker {
public:
    explicit OperationTracker(core::TaskId task_id);

    core::Result<void> register_operation(core::Operation op,
        std::optional<std::string> model_call_id = {},
        std::optional<core::OperationId> source_inference_op = {});
    core::Result<void> mark_accepted(const core::OperationId& id, core::SystemTimePoint observed_at);
    core::Result<void> mark_running(const core::OperationId& id);
    core::Result<ReceiptApplyResult> apply_observation(const core::Observation& obs,
        core::GoalRevision current_goal_revision, bool task_is_terminal);

    const TrackedOperation* find(const core::OperationId& id) const;
    bool has_in_flight() const noexcept { return !in_flight_.empty(); }
    std::vector<core::OperationSummary> in_flight_summaries() const;
    const std::vector<OperationAuditEntry>& audit_log() const noexcept { return audit_; }

private:
    core::TaskId task_id_;
    std::map<core::OperationId, TrackedOperation> operations_;
    // Project small snapshots without walking the entire receipt history.
    std::set<core::OperationId> in_flight_;
    std::vector<OperationAuditEntry> audit_;
};

}  // namespace concrete::runtime
