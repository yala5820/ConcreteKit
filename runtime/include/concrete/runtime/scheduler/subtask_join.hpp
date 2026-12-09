#pragma once

#include <concrete/contracts/core/decision.hpp>
#include <concrete/contracts/core/result.hpp>

#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace concrete::runtime {

struct SubtaskOutcome {
    core::TaskId child_task_id;
    core::TaskState final_state;
    std::optional<core::Error> terminal_error;
    std::optional<core::CancelReason> cancel_reason;
    std::optional<core::ObservationSummary> last_observation;
};

struct SubtaskJoinResult {
    core::OperationId delegate_operation_id;
    core::TaskId parent_task_id;
    core::GoalRevision parent_goal_revision;
    core::JoinPolicy policy;
    bool succeeded;  // BestEffort waits for everyone and requires at least one success.
    std::vector<SubtaskOutcome> outcomes;
    std::vector<core::TaskId> children_to_cancel;
    // Event payload uses these field names, integer enums and decimal-string revisions.
    core::Value to_value() const;
};

// Serialized by the scheduler. Operation IDs are scoped to the parent task.
class SubtaskJoinTracker {
public:
    core::Result<void> register_group(core::TaskId parent_task_id, core::GoalRevision parent_goal_revision,
        core::OperationId delegate_op_id, core::JoinPolicy policy, std::vector<core::TaskId> child_ids);
    std::optional<SubtaskJoinResult> on_child_terminal(const SubtaskOutcome& outcome);
    std::vector<core::TaskId> active_children_of(const core::TaskId& parent_id) const;

private:
    using Key = std::pair<core::TaskId, core::OperationId>;
    struct Group {
        core::GoalRevision revision;
        core::JoinPolicy policy;
        std::vector<core::TaskId> children;
        std::map<core::TaskId, SubtaskOutcome> outcomes;
        std::size_t successes = 0;
        bool resolved = false;
    };
    std::map<Key, Group> groups_;
    std::map<core::TaskId, Key> membership_;
};

}  // namespace concrete::runtime
