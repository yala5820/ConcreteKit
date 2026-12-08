#pragma once

#include <concrete/api/agent_engine.hpp>

#include <charconv>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace concrete::test::app {
using namespace concrete::api;

inline core::OutputDirective confirmation_prompt(const SubmitTaskReceipt& task, const core::OperationId& operation,
                                                  const core::EventId& id, const std::string& text) {
    return {core::OutputDirectiveKind::ConfirmationPrompt, task.task_id, task.session_id, operation,
            core::Value::Object{{"prompt_id", id.value}, {"goal_revision", std::to_string(task.goal_revision.value())},
                                {"prompt", text}}};
}

inline std::optional<ConfirmationReply> confirmation_reply(const core::OutputDirective& directive) {
    const auto* payload = directive.payload.get_if<core::Value::Object>();
    if (directive.kind != core::OutputDirectiveKind::ConfirmationPrompt || !directive.operation_id || !payload) return {};
    const auto field = [&](const char* name) {
        const auto it = payload->find(name);
        return it == payload->end() ? nullptr : it->second.get_if<std::string>();
    };
    const auto* id = field("prompt_id");
    const auto* revision = field("goal_revision");
    const auto* prompt = field("prompt");
    if (!id || id->empty() || !revision || !prompt || prompt->empty()) return {};
    std::uint64_t number{};
    const auto* end = revision->data() + revision->size();
    const auto parsed = std::from_chars(revision->data(), end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
    return ConfirmationReply{directive.task_id, *directive.operation_id, core::GoalRevision{number}, core::EventId{*id}};
}

// A synchronous, single-task fixture with one host-bound confirmation prompt.
class EngineStub final : public IAgentEngine, public IOutputObserver {
public:
    ReadinessState state = ReadinessState::Uninitialized;
    ReadinessState readiness() const noexcept override { return state; }
    core::Result<SubmitTaskReceipt> submit_task(const SubmitTaskRequest& request,
                                               std::shared_ptr<IOutputObserver> observer) override {
        using Result = core::Result<SubmitTaskReceipt>;
        if (state != ReadinessState::CoreReady && state != ReadinessState::ModelReady && state != ReadinessState::ServiceReady) {
            return Result::failure({core::ErrorCode::ResourceUnavailable, "intake closed"});
        }
        if (task_) return Result::failure({core::ErrorCode::QueueFull, "one task per fixture"});
        core::Task task;
        task.task_id = core::TaskId{"task-1"};
        task.session_id = request.session_id;
        task.goal = request.goal;
        task.goal_revision = core::GoalRevision{1};
        task.priority = request.priority;
        task.allow_cloud_upload = request.allow_cloud_upload;
        task.mode = request.requested_mode.value_or(core::ExecutionMode::Loop);
        task.budget = request.budget;
        task.deadline = request.deadline;
        task.state = core::TaskState::Running;
        task_ = std::move(task);
        observer_ = std::move(observer);
        const SubmitTaskReceipt accepted{task_->task_id, task_->session_id, task_->goal_revision, task_->state};
        notify(core::OutputDirectiveKind::StatusUpdate, "running");
        return Result::success(accepted);
    }
    core::Result<core::GoalRevision> update_goal(const UpdateGoalRequest& request) override {
        using Result = core::Result<core::GoalRevision>;
        auto current = require_live(request.task_id);
        if (!current.ok()) return Result::failure(current.error());
        if (request.expected_goal_revision && request.expected_goal_revision != task_->goal_revision) {
            return Result::failure({core::ErrorCode::VersionMismatch, "stale goal"});
        }
        const auto next = task_->goal_revision.next();
        if (!next) return Result::failure({core::ErrorCode::InternalError, "revision exhausted"});
        task_->goal = request.goal;
        task_->goal_revision = *next;
        if (prompt_id_) {
            prompt_id_.reset();
            if (task_->state == core::TaskState::Waiting) task_->state = core::TaskState::Running;
        }
        return Result::success(*next);
    }
    core::Result<void> cancel_task(const core::TaskId& id, core::CancelReason reason) override {
        auto cancelled = transition(id, core::TaskState::Cancelled);
        if (cancelled.ok()) {
            task_->cancel_reason = reason;
            prompt_id_.reset();
            notify(core::OutputDirectiveKind::TaskFinished, "cancelled");
            observer_.reset();
        }
        return cancelled;
    }
    core::Result<void> suspend_task(const core::TaskId& id) override { return transition(id, core::TaskState::Suspended); }
    core::Result<void> resume_task(const core::TaskId& id) override {
        if (task_ && task_->task_id == id && task_->state != core::TaskState::Suspended) {
            return core::Result<void>::failure({core::ErrorCode::IllegalStateTransition, "task is not suspended"});
        }
        auto resumed = transition(id, core::TaskState::Running);
        if (resumed.ok() && prompt_id_) task_->state = core::TaskState::Waiting;
        return resumed;
    }
    core::Result<void> submit_user_input(const core::TaskId& id, const core::Value& input,
                                        std::optional<core::OperationId> in_reply_to) override {
        auto current = require_live(id);
        if (!current.ok()) return current;
        if (in_reply_to) return core::Result<void>::failure({core::ErrorCode::NotFound, "no open user question"});
        task_->facts["input"] = input;
        return core::Result<void>::success();
    }
    core::Result<void> submit_confirmation(const ConfirmationReply& reply) override {
        auto current = require_live(reply.task_id);
        if (!current.ok()) return current;
        if (reply.goal_revision != task_->goal_revision) {
            return core::Result<void>::failure({core::ErrorCode::VersionMismatch, "stale approval"});
        }
        if (!prompt_id_ || *prompt_id_ != reply.prompt_id || reply.operation_id != operation_ ||
            task_->state != core::TaskState::Waiting) {
            return core::Result<void>::failure({core::ErrorCode::NotFound, "no matching pending prompt"});
        }
        task_->facts["approved"] = reply.approved;
        task_->facts["approved_by"] = "authenticated-operator";  // Test host's principal.
        prompt_id_.reset();
        return transition(reply.task_id, core::TaskState::Running);
    }
    core::Result<core::TaskSnapshot> query_task(const core::TaskId& id) const override {
        using Result = core::Result<core::TaskSnapshot>;
        if (!task_ || task_->task_id != id) return Result::failure({core::ErrorCode::NotFound, "unknown task"});
        return Result::success(core::TaskSnapshot{*task_});
    }
    // Input from the task runner. Retain the prompt binding before publishing it.
    void on_directive(const core::OutputDirective& directive) override {
        const auto binding = confirmation_reply(directive);
        if (!binding || !task_ || task_->session_id != directive.session_id ||
            task_->goal_revision != binding->goal_revision || !transition(binding->task_id, core::TaskState::Waiting).ok()) return;
        prompt_id_ = binding->prompt_id;
        operation_ = binding->operation_id;
        if (auto observer = observer_) observer->on_directive(directive);
    }
private:
    core::Result<void> require_live(const core::TaskId& id) const {
        if (!task_ || task_->task_id != id) return core::Result<void>::failure({core::ErrorCode::NotFound, "unknown task"});
        if (core::is_terminal(task_->state)) return core::Result<void>::failure({core::ErrorCode::IllegalStateTransition, "terminal task"});
        return core::Result<void>::success();
    }
    core::Result<void> transition(const core::TaskId& id, core::TaskState next) {
        auto live = require_live(id);
        if (!live.ok()) return live;
        if (!core::can_transition(task_->state, next)) {
            return core::Result<void>::failure({core::ErrorCode::IllegalStateTransition, "invalid transition"});
        }
        task_->state = next;
        return core::Result<void>::success();
    }
    void notify(core::OutputDirectiveKind kind, core::Value payload, std::optional<core::OperationId> op = {}) {
        if (auto observer = observer_) observer->on_directive({kind, task_->task_id, task_->session_id, op, std::move(payload)});
    }
    std::optional<core::Task> task_;
    std::shared_ptr<IOutputObserver> observer_;
    core::OperationId operation_;
    std::optional<core::EventId> prompt_id_;
};

struct Recorder final : IOutputObserver {
    explicit Recorder(std::vector<core::OutputDirective>& out) : out_(out) {}
    void on_directive(const core::OutputDirective& directive) override { out_.push_back(directive); }
    std::vector<core::OutputDirective>& out_;
};
}  // namespace concrete::test::app
