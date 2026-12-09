#pragma once

#include <concrete/runtime/loop/hook_chain.hpp>
#include <concrete/runtime/loop/operation_dispatcher.hpp>
#include <concrete/runtime/scheduler/event_sink.hpp>

#include <functional>

namespace concrete::runtime {

struct LoopDependencies {
    decision::IDecisionPolicy& decision_policy;
    IOperationDispatcher& dispatcher;
    IEventSink& event_sink;
    decision::ICompletionValidator* completion_validator = nullptr;
    IToolSnapshotSource* tool_snapshots = nullptr;
    std::vector<decision::ILifecycleHook*> hooks{};
    std::function<void(const core::OutputDirective&)> on_output{};
    std::function<void(const core::TaskId&, core::SteadyTimePoint, core::Event)> schedule_timer{};
};

// Dependencies are borrowed and may be called concurrently for different tasks.
// Keep them and this driver alive until scheduler shutdown.
class LoopCore final : public ITaskDriver {
public:
    explicit LoopCore(LoopDependencies dependencies);
    ~LoopCore() override;
    void on_task_event(TaskMachine&, const core::Event&, core::SteadyTimePoint) override;
    bool wants_terminal_event() const noexcept override { return true; }

    // Trusted host entry point after authenticating the approver. The public
    // event carries only the prompt binding and the answer, never its authority.
    bool submit_confirmation(const core::TaskId&, const core::EventId& prompt_id,
                             const core::OperationId&, tool::ConfirmationRecord record);
private:
    void on_scheduled_event(TaskMachine&, const core::Event&, core::SteadyTimePoint,
                            const core::CancelToken& scheduler_cancel) override;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace concrete::runtime
