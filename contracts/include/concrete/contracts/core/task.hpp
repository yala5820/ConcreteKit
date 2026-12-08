#pragma once

#include <concrete/contracts/core/budget.hpp>
#include <concrete/contracts/core/cancel.hpp>
#include <concrete/contracts/core/error.hpp>
#include <concrete/contracts/core/observation.hpp>

#include <optional>
#include <string>
#include <vector>

namespace concrete::core {

enum class TaskState { Pending, Running, Waiting, Suspended, Completed, Failed, Cancelled };

constexpr bool is_terminal(TaskState state) noexcept {
    return state == TaskState::Completed || state == TaskState::Failed || state == TaskState::Cancelled;
}

constexpr bool can_transition(TaskState from, TaskState to) noexcept {
    switch (from) {
    case TaskState::Pending:
        return to == TaskState::Running || to == TaskState::Cancelled;
    case TaskState::Running:
        return to == TaskState::Waiting || to == TaskState::Suspended || is_terminal(to);
    case TaskState::Waiting:
        return to == TaskState::Running || to == TaskState::Suspended ||
               to == TaskState::Failed || to == TaskState::Cancelled;
    case TaskState::Suspended:
        return to == TaskState::Running || to == TaskState::Failed || to == TaskState::Cancelled;
    case TaskState::Completed:
    case TaskState::Failed:
    case TaskState::Cancelled:
        return false;
    }
    return false;
}

enum class ExecutionMode { Loop, Pipeline };

struct TaskGoal {
    std::string objective;
    Value constraints;
    Value completion_criteria;
};

struct Task {
    TaskId task_id;
    SessionId session_id;
    std::optional<TaskId> parent_task_id;
    TaskGoal goal;
    GoalRevision goal_revision;
    std::optional<PlanRevision> plan_revision;
    TaskPriority priority = TaskPriority::Normal;
    TaskState state = TaskState::Pending;
    ExecutionMode mode = ExecutionMode::Loop;
    Deadline deadline;
    TaskBudget budget;
    BudgetUsage usage;
    Value::Object facts;
    std::vector<OperationSummary> in_flight;
    std::optional<ObservationSummary> last_observation;
    bool allow_cloud_upload = false;
    std::optional<Error> terminal_error{};
    std::optional<CancelReason> cancel_reason{};
};

// Own the facts and compact progress records as of one scheduler step.
// A snapshot can outlive the task or be handed to another thread.
class TaskSnapshot {
public:
    explicit TaskSnapshot(const Task& task)
        : task_(task), remaining_(assess_budget(task_.budget, task_.usage).remaining) {}

    const Task& task() const & noexcept { return task_; }
    const Task& task() const && = delete;
    const TaskBudget& remaining_budget() const & noexcept { return remaining_; }
    const TaskBudget& remaining_budget() const && = delete;

private:
    Task task_;
    TaskBudget remaining_;
};

}  // namespace concrete::core
