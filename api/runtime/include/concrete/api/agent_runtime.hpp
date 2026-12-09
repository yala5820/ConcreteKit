#pragma once

#include <concrete/api/agent_engine.hpp>
#include <concrete/contracts/tool/guard.hpp>
#include <concrete/runtime/scheduler/task_scheduler.hpp>

namespace concrete::api {

struct ModeDriverBinding {
    runtime::ITaskDriver& driver;
    std::function<bool(const core::TaskId&, const core::EventId&, const core::OperationId&,
                       tool::ConfirmationRecord)> submit_confirmation{};
};

template<class Driver> ModeDriverBinding bind_mode_driver(Driver& driver) {
    return {driver, [&driver](const auto& task, const auto& prompt, const auto& op, auto record) {
        return driver.submit_confirmation(task, prompt, op, std::move(record));
    }};
}

class ITaskModeRouter {
public:
    virtual ~ITaskModeRouter() = default;
    virtual core::ExecutionMode select(const SubmitTaskRequest&, const core::TaskSnapshot* parent) const = 0;
};

using ConfirmationAuthenticator = std::function<std::optional<tool::ConfirmationRecord>(
    const ConfirmationReply&, const core::TaskSnapshot&, core::SteadyTimePoint)>;

struct AgentRuntimeDependencies {
    runtime::TaskScheduler& scheduler;
    ModeDriverBinding loop_driver;
    std::optional<ModeDriverBinding> pipeline_driver{};
    ITaskModeRouter* router = nullptr;
    ConfirmationAuthenticator authenticate{};
    std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now;
    std::shared_ptr<IOutputObserver> observer{};
};

// Keep the borrowed scheduler and mode drivers alive through shutdown. Wire
// each driver's output callback to emit_output at the composition root.
class AgentRuntime final : public IAgentEngine {
public:
    explicit AgentRuntime(AgentRuntimeDependencies);
    ~AgentRuntime() override;
    ReadinessState readiness() const noexcept override;
    core::Result<void> set_readiness(ReadinessState);
    // As with TaskScheduler, a driver callback can request shutdown. Its owner
    // drains callbacks and reaches Stopped by calling shutdown outside the strand.
    void shutdown() noexcept;

    core::Result<SubmitTaskReceipt> submit_task(const SubmitTaskRequest&,
                                               std::shared_ptr<IOutputObserver> = {}) override;
    core::Result<core::GoalRevision> update_goal(const UpdateGoalRequest&) override;
    core::Result<void> cancel_task(const core::TaskId&, core::CancelReason = core::CancelReason::UserRequested) override;
    core::Result<void> suspend_task(const core::TaskId&) override;
    core::Result<void> resume_task(const core::TaskId&) override;
    core::Result<void> submit_user_input(const core::TaskId&, const core::Value&,
                                        std::optional<core::OperationId> = {}) override;
    core::Result<void> submit_confirmation(const ConfirmationReply&) override;
    core::Result<core::TaskSnapshot> query_task(const core::TaskId&) const override;
    void emit_output(const core::OutputDirective&);

    // Called with the registered Delegate operation. nullopt in the overload
    // asks the router to choose each child's mode using its goal and parent.
    core::Result<std::vector<core::TaskId>> spawn_subtasks(const core::Operation&, const core::DelegateProposal&);
    core::Result<std::vector<core::TaskId>> spawn_subtasks(const core::Operation&, const core::DelegateProposal&,
                                                          std::optional<core::ExecutionMode> requested_mode);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace concrete::api
