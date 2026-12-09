#pragma once

#include <concrete/contracts/core/decision.hpp>
#include <concrete/contracts/core/event.hpp>
#include <concrete/contracts/telemetry/trace.hpp>
#include <concrete/runtime/task/operation_tracker.hpp>
#include <concrete/runtime/task/runtime_control.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace concrete::runtime {

struct TaskCreateParams {
    core::TaskId task_id;
    core::SessionId session_id;
    std::optional<core::TaskId> parent_task_id;
    core::TaskGoal goal;
    core::TaskPriority priority = core::TaskPriority::Normal;
    core::ExecutionMode mode = core::ExecutionMode::Loop;
    core::Deadline deadline;
    core::TaskBudget budget;
    bool allow_cloud_upload = false;
    core::Value::Object initial_facts;
    core::SteadyTimePoint created_at = std::chrono::steady_clock::now();
    std::optional<core::CancelToken> parent_cancel;
    RuntimeControlPolicy control_policy;
    std::optional<telemetry::TraceContext> trace{};
};

struct EventApplyResult {
    bool state_changed = false;
    // Eligible for a decision step. The driver must still call allow_advance.
    bool can_advance = false;
    std::optional<ReceiptApplyResult> receipt_result;
};

// One owner serializes all calls for a task. A snapshot can outlive the machine.
class TaskMachine {
public:
    static core::Result<TaskMachine> create(TaskCreateParams params);
    TaskMachine(const TaskMachine&) = delete;
    TaskMachine& operator=(const TaskMachine&) = delete;
    TaskMachine(TaskMachine&&) = default;
    TaskMachine& operator=(TaskMachine&&) = default;

    core::Result<void> transition_to(core::TaskState next, core::SteadyTimePoint now);
    core::Result<void> start(core::SteadyTimePoint now);
    core::Result<void> enter_waiting(core::SteadyTimePoint now);
    core::Result<void> wake(core::SteadyTimePoint now);
    core::Result<void> suspend(core::SteadyTimePoint now);
    core::Result<void> resume(core::SteadyTimePoint now);
    core::Result<void> complete(core::SteadyTimePoint now);
    core::Result<void> fail(core::Error error, core::SteadyTimePoint now);
    core::Result<void> cancel(core::CancelReason reason, core::SteadyTimePoint now);
    core::TaskState state() const noexcept { return task_.state; }
    core::CancelToken cancel_token() const noexcept { return task_cancel_.token(); }

    core::Result<core::GoalRevision> update_goal(core::TaskGoal new_goal,
        std::optional<core::GoalRevision> expected_revision, core::SteadyTimePoint now);
    std::optional<telemetry::TraceContext> operation_trace(const core::Operation&, core::SteadyTimePoint) const;
    void set_plan_revision(core::PlanRevision revision) { task_.plan_revision = revision; }
    void set_active_tool_snapshot(core::ToolSnapshotVersion version) { active_tool_snapshot_ = version; }
    core::Result<void> validate_decision(const core::Decision& decision) const;

    core::Result<core::Operation> prepare_operation(core::Operation op,
        std::optional<std::string> model_call_id = {},
        std::optional<core::OperationId> source_inference_op = {});
    core::Result<EventApplyResult> apply_event(const core::Event& event, core::SteadyTimePoint now);
    const OperationTracker& operations() const noexcept { return operations_; }

    void set_fact(std::string key, core::Value value);
    void record_step();
    void record_inference(std::uint64_t in_tokens, std::uint64_t out_tokens);
    void record_retry();
    void record_subtask_spawned();
    void record_action_fingerprint(std::string_view fingerprint) { control_.record_action_fingerprint(fingerprint); }
    void record_decision_rejection() { control_.record_rejection(); }
    void record_progress() { control_.record_progress(); }
    AdvanceCheckResult allow_advance(core::SteadyTimePoint now);
    core::TaskSnapshot snapshot(core::SteadyTimePoint now) const;

private:
    explicit TaskMachine(TaskCreateParams params);
    core::Result<void> change_state(core::TaskState next, core::SteadyTimePoint now);
    core::Duration elapsed(core::SteadyTimePoint now) const;
    void add_usage(std::uint64_t& counter, std::uint64_t amount, bool bounded);

    core::Task task_;
    std::optional<telemetry::TraceContext> trace_;
    core::SteadyTimePoint created_at_;
    core::CancelSource task_cancel_;
    core::CancelSource generation_cancel_;
    RuntimeControl control_;
    OperationTracker operations_;
    std::optional<core::ToolSnapshotVersion> active_tool_snapshot_;
    bool counter_budget_exceeded_ = false;
};

}  // namespace concrete::runtime
