#pragma once

#include <concrete/runtime/scheduler/event_sink.hpp>
#include <concrete/runtime/scheduler/executor.hpp>
#include <concrete/runtime/scheduler/subtask_join.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

namespace concrete::runtime {

using TimerId = std::uint64_t;
struct SchedulerOptions {
    // Called outside scheduler locks; supply a thread-safe, nonthrowing clock.
    std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now;
    // Use false and poll_timers when the host advances a virtual clock in discrete steps.
    bool background_timers = true;
};

struct TaskSubmission {
    TaskCreateParams params;
    std::reference_wrapper<ITaskDriver> driver;
};
struct DelegationGroup {
    core::TaskId parent;
    core::GoalRevision revision;
    core::OperationId operation;
    core::JoinPolicy policy;
};

// Executor and registered drivers are borrowed through shutdown. Keep the
// executor accepting work until shutdown. Stop external callers before destruction.
class TaskScheduler final : public IEventSink {
public:
    explicit TaskScheduler(IExecutor& executor, SchedulerOptions options = {});
    ~TaskScheduler() override;
    TaskScheduler(const TaskScheduler&) = delete;
    TaskScheduler& operator=(const TaskScheduler&) = delete;

    core::Result<core::TaskId> register_task(TaskCreateParams params, ITaskDriver& driver);
    core::Result<void> register_subtask_group(const core::TaskId& parent_id, const core::OperationId& delegate_op_id,
        core::JoinPolicy policy, std::vector<core::TaskId> child_ids);
    // Atomically admit and enqueue a root task or an entire delegation group.
    // Children inherit the live parent's cancellation, deadline and remaining budget.
    core::Result<void> submit_tasks(std::vector<TaskSubmission>, std::optional<DelegationGroup> group = {});
    bool post_event(core::Event event) noexcept override;

    // Same-task calls from a driver are reentrant. External updates wait for
    // the current turn. A driver targeting another busy task gets ResourceUnavailable.
    core::Result<core::GoalRevision> update_goal(const core::TaskId& task_id, core::TaskGoal new_goal,
        std::optional<core::GoalRevision> expected_revision = {});
    // Inherited tokens observe ParentCancelled immediately. The mailbox event
    // records the initiating reason in the addressed task's terminal snapshot.
    core::Result<void> cancel_task(const core::TaskId& task_id,
        core::CancelReason reason = core::CancelReason::UserRequested);
    // Snapshot of the latest published turn, or live state for the owning driver.
    core::Result<core::TaskSnapshot> query_task(const core::TaskId& task_id) const;

    core::Result<TimerId> schedule_timer(const core::TaskId& task_id, core::SteadyTimePoint fire_at, core::Event event);
    bool cancel_timer(TimerId timer_id) noexcept;
    void poll_timers(core::SteadyTimePoint now);

    // Closes intake and drains accepted mailbox work. The caller may execute
    // final turns (including in manual mode). From a driver this only requests
    // closure; the owner completes shutdown outside callbacks before destruction.
    void shutdown() noexcept;
    // Close intake and cancel active tasks. Returns true once all callbacks have drained.
    bool shutdown(core::CancelReason reason) noexcept;

private:
    bool stop(std::optional<core::CancelReason>) noexcept;
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace concrete::runtime
