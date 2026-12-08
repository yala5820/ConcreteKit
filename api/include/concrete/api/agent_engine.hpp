#pragma once

#include <concrete/contracts/core/event.hpp>
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/task.hpp>
#include <concrete/contracts/telemetry/trace.hpp>

#include <memory>
#include <optional>

namespace concrete::api {

enum class ReadinessState { Uninitialized, CoreReady, ModelReady, ServiceReady, Stopping, Stopped };

struct SubmitTaskRequest {
    core::SessionId session_id;
    core::TaskGoal goal;
    core::TaskPriority priority = core::TaskPriority::Normal;
    std::optional<core::ExecutionMode> requested_mode;
    core::TaskBudget budget;
    core::Deadline deadline;
    bool allow_cloud_upload = false;
    std::optional<telemetry::TraceContext> trace;
};

struct SubmitTaskReceipt {
    core::TaskId task_id;
    core::SessionId session_id;
    core::GoalRevision goal_revision;
    core::TaskState state = core::TaskState::Pending;
};

struct UpdateGoalRequest {
    core::TaskId task_id;
    core::TaskGoal goal;
    std::optional<core::GoalRevision> expected_goal_revision;
};

// ConfirmationPrompt carries task_id and operation_id in the directive envelope.
// Its object payload contains string fields prompt_id, goal_revision (unsigned
// decimal) and prompt (display text). Echo the binding in the typed reply.
struct ConfirmationReply {
    core::TaskId task_id;
    core::OperationId operation_id;
    core::GoalRevision goal_revision;
    // Host-issued ID carried by the ConfirmationPrompt payload. Resolve the
    // pending action and recheck its binding, approver and expiry at submission.
    core::EventId prompt_id;
    // The trusted host authenticates the caller and binds ConfirmationRecord::approved_by
    // to that principal. Reply data alone cannot establish the approver's identity.
    bool approved = false;
};

class IOutputObserver {
public:
    virtual ~IOutputObserver() = default;
    virtual void on_directive(const core::OutputDirective& directive) = 0;
};

class IAgentEngine {
public:
    virtual ~IAgentEngine() = default;
    // CoreReady opens task intake. ModelReady and ServiceReady signal the
    // corresponding model and product capabilities. Stopping closes intake.
    virtual ReadinessState readiness() const noexcept = 0;
    // A per-task observer may outlive this call. Retain it through the last
    // directive, and invoke callbacks outside engine locks.
    virtual core::Result<SubmitTaskReceipt> submit_task(const SubmitTaskRequest& request,
        std::shared_ptr<IOutputObserver> observer = {}) = 0;
    // Atomically compare the supplied revision and return the new revision.
    // A mismatch returns VersionMismatch and leaves the current goal intact.
    virtual core::Result<core::GoalRevision> update_goal(const UpdateGoalRequest& request) = 0;
    virtual core::Result<void> cancel_task(const core::TaskId& task_id,
                                          core::CancelReason reason = core::CancelReason::UserRequested) = 0;
    virtual core::Result<void> suspend_task(const core::TaskId& task_id) = 0;
    virtual core::Result<void> resume_task(const core::TaskId& task_id) = 0;
    virtual core::Result<void> submit_user_input(const core::TaskId& task_id, const core::Value& input,
                                                std::optional<core::OperationId> in_reply_to = {}) = 0;
    virtual core::Result<void> submit_confirmation(const ConfirmationReply& reply) = 0;
    virtual core::Result<core::TaskSnapshot> query_task(const core::TaskId& task_id) const = 0;
};

}  // namespace concrete::api
