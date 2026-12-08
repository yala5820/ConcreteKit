#include <concrete/api/agent_engine.hpp>

#include "ck_test.hpp"

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

using namespace concrete::api;
namespace core = concrete::core;

namespace {
// A synchronous, single-task fixture with one host-bound confirmation prompt.
class EngineStub final : public IAgentEngine {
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
    core::Result<void> cancel_task(const core::TaskId& id, core::CancelReason) override {
        auto cancelled = transition(id, core::TaskState::Cancelled);
        if (cancelled.ok()) {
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
        prompt_id_.reset();
        return transition(reply.task_id, core::TaskState::Running);
    }
    core::Result<core::TaskSnapshot> query_task(const core::TaskId& id) const override {
        using Result = core::Result<core::TaskSnapshot>;
        if (!task_ || task_->task_id != id) return Result::failure({core::ErrorCode::NotFound, "unknown task"});
        return Result::success(core::TaskSnapshot{*task_});
    }
    void ask_confirmation(core::EventId id) {
        transition(task_->task_id, core::TaskState::Waiting).value();
        prompt_id_ = std::move(id);
        notify(core::OutputDirectiveKind::ConfirmationPrompt, prompt_id_->value, operation_);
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
    const core::OperationId operation_{"operation-1"};
    std::optional<core::EventId> prompt_id_;
};

struct Recorder final : IOutputObserver {
    explicit Recorder(std::vector<core::OutputDirective>& out) : out_(out) {}
    void on_directive(const core::OutputDirective& directive) override { out_.push_back(directive); }
    std::vector<core::OutputDirective>& out_;
};
}  // namespace

CK_TEST(AgentEngine, ReadinessSeparatesIntakeFromModelAndService) {
    static_assert(std::has_virtual_destructor_v<IAgentEngine> && std::has_virtual_destructor_v<IOutputObserver>);
    for (const auto state : {ReadinessState::Uninitialized, ReadinessState::CoreReady, ReadinessState::ModelReady,
                             ReadinessState::ServiceReady, ReadinessState::Stopping, ReadinessState::Stopped}) {
        EngineStub fixture;
        IAgentEngine& engine = fixture;
        fixture.state = state;
        CK_EXPECT_EQ(engine.readiness(), state);
        SubmitTaskRequest request;
        request.session_id = core::SessionId{"session"};
        request.goal.objective = "inspect";
        CK_EXPECT_FALSE(request.allow_cloud_upload);
        const auto receipt = engine.submit_task(request);
        const bool intake = state == ReadinessState::CoreReady || state == ReadinessState::ModelReady || state == ReadinessState::ServiceReady;
        CK_ASSERT_EQ(receipt.ok(), intake);
        if (intake) CK_EXPECT_EQ(receipt.value().session_id, request.session_id);
        else CK_EXPECT_EQ(receipt.error().code, core::ErrorCode::ResourceUnavailable);
    }
}

CK_TEST(AgentEngine, GoalRevisionIsAtomicAndSnapshotsAreDetached) {
    EngineStub fixture;
    fixture.state = ReadinessState::CoreReady;
    IAgentEngine& engine = fixture;
    SubmitTaskRequest request;
    request.session_id = core::SessionId{"s"};
    request.goal.objective = "old";
    request.requested_mode = core::ExecutionMode::Pipeline;
    const auto accepted = engine.submit_task(request);
    CK_ASSERT_TRUE(accepted.ok());
    const auto& id = accepted.value().task_id;
    CK_EXPECT_FALSE(engine.query_task(core::TaskId{"missing"}).ok());
    const auto snapshot = engine.query_task(id);
    CK_ASSERT_TRUE(snapshot.ok());
    CK_EXPECT_EQ(snapshot.value().task().mode, core::ExecutionMode::Pipeline);
    UpdateGoalRequest update{id, {"new", {}, {}}, accepted.value().goal_revision};
    const auto revised = engine.update_goal(update);
    CK_ASSERT_TRUE(revised.ok());
    CK_EXPECT_EQ(revised.value(), core::GoalRevision{2});
    update.goal.objective = "stale overwrite";
    const auto stale = engine.update_goal(update);
    CK_ASSERT_TRUE(!stale.ok());
    CK_EXPECT_EQ(stale.error().code, core::ErrorCode::VersionMismatch);
    const auto latest = engine.query_task(id);
    CK_ASSERT_TRUE(latest.ok());
    CK_EXPECT_EQ(latest.value().task().goal.objective, "new");
    CK_EXPECT_EQ(latest.value().task().goal_revision, revised.value());
    CK_EXPECT_EQ(snapshot.value().task().goal.objective, "old");
    update.expected_goal_revision.reset();
    CK_EXPECT_EQ(engine.update_goal(update).value(), core::GoalRevision{3});
}

CK_TEST(AgentEngine, ObserverLifetimeAndCorrelatedConfirmation) {
    std::vector<core::OutputDirective> directives;
    EngineStub fixture;
    fixture.state = ReadinessState::ServiceReady;
    IAgentEngine& engine = fixture;
    SubmitTaskRequest request;
    request.session_id = core::SessionId{"s"};
    auto observer = std::make_shared<Recorder>(directives);
    std::weak_ptr<IOutputObserver> retained = observer;
    const auto accepted = engine.submit_task(request, observer);
    CK_ASSERT_TRUE(accepted.ok());
    observer.reset();
    CK_EXPECT_FALSE(retained.expired());
    const auto& id = accepted.value().task_id;
    CK_ASSERT_TRUE(engine.suspend_task(id).ok());
    const auto paused = engine.query_task(id).value();
    CK_EXPECT_EQ(paused.task().state, core::TaskState::Suspended);
    CK_ASSERT_TRUE(engine.resume_task(id).ok());
    fixture.ask_confirmation(core::EventId{"prompt-1"});
    CK_ASSERT_EQ(directives.size(), 2u);
    const auto& prompt = directives.back();
    CK_ASSERT_EQ(prompt.kind, core::OutputDirectiveKind::ConfirmationPrompt);
    CK_ASSERT_TRUE(prompt.operation_id);
    const auto* token = prompt.payload.get_if<std::string>();
    CK_ASSERT_TRUE(token);
    ConfirmationReply reply{prompt.task_id, *prompt.operation_id, accepted.value().goal_revision, core::EventId{*token}};
    CK_EXPECT_FALSE(reply.approved);
    CK_ASSERT_TRUE(engine.submit_user_input(id, "yes").ok());
    auto waiting = engine.query_task(id).value();
    CK_EXPECT_EQ(waiting.task().state, core::TaskState::Waiting);
    CK_EXPECT_EQ(waiting.task().facts.at("input"), core::Value{"yes"});
    auto wrong = reply;
    wrong.operation_id = core::OperationId{"other"};
    CK_EXPECT_FALSE(engine.submit_confirmation(wrong).ok());
    CK_ASSERT_TRUE(engine.submit_confirmation(reply).ok());
    auto denied = engine.query_task(id).value();
    CK_EXPECT_EQ(denied.task().facts.at("approved"), core::Value{false});

    fixture.ask_confirmation(core::EventId{"prompt-2"});
    reply.approved = true;
    CK_EXPECT_FALSE(engine.submit_confirmation(reply).ok());  // Previous prompt, same operation.
    reply.prompt_id = core::EventId{"prompt-2"};
    auto revised = engine.update_goal({id, {"updated", {}, {}}, reply.goal_revision});
    CK_ASSERT_TRUE(revised.ok());
    const auto stale = engine.submit_confirmation(reply);
    CK_ASSERT_TRUE(!stale.ok());
    CK_EXPECT_EQ(stale.error().code, core::ErrorCode::VersionMismatch);
    fixture.ask_confirmation(core::EventId{"prompt-3"});
    reply.prompt_id = core::EventId{"prompt-3"};
    reply.goal_revision = revised.value();
    CK_ASSERT_TRUE(engine.submit_confirmation(reply).ok());
    auto approved = engine.query_task(id).value();
    CK_EXPECT_EQ(approved.task().facts.at("approved"), core::Value{true});
    CK_ASSERT_TRUE(engine.cancel_task(id).ok());
    auto cancelled = engine.query_task(id).value();
    CK_EXPECT_EQ(cancelled.task().state, core::TaskState::Cancelled);
    CK_EXPECT_FALSE(engine.resume_task(id).ok());
    CK_EXPECT_FALSE(engine.submit_confirmation(reply).ok());
    CK_EXPECT_EQ(directives.back().kind, core::OutputDirectiveKind::TaskFinished);
    CK_EXPECT_EQ(directives.back().session_id, request.session_id);
    CK_EXPECT_TRUE(retained.expired());
}
