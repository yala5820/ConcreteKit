#pragma once

#include <concrete/runtime/loop/hook_chain.hpp>
#include <concrete/runtime/loop/operation_dispatcher.hpp>
#include <concrete/runtime/scheduler/event_sink.hpp>

#include <functional>

namespace concrete::runtime {

struct StepDriverDependencies {
    IOperationDispatcher& dispatcher;
    IEventSink& event_sink;
    decision::ICompletionValidator* completion_validator = nullptr;
    IToolSnapshotSource* tool_snapshots = nullptr;
    std::vector<decision::ILifecycleHook*> hooks{};
    std::function<void(const core::OutputDirective&)> on_output{};
    std::function<void(const core::TaskId&, core::SteadyTimePoint, core::Event)> schedule_timer{};
};

struct LoopDependencies : StepDriverDependencies {
    decision::IDecisionPolicy& decision_policy;
    LoopDependencies(decision::IDecisionPolicy& policy, IOperationDispatcher& dispatcher, IEventSink& sink,
                     decision::ICompletionValidator* validator = nullptr, IToolSnapshotSource* tools = nullptr,
                     std::vector<decision::ILifecycleHook*> hooks = {},
                     std::function<void(const core::OutputDirective&)> output = {},
                     std::function<void(const core::TaskId&, core::SteadyTimePoint, core::Event)> timer = {})
        : StepDriverDependencies{dispatcher, sink, validator, tools, std::move(hooks), std::move(output),
                                 std::move(timer)}, decision_policy(policy) {}
};

// A local state change yields the strand before taking another decision. Only
// the owning driver receives the machine. Product step handlers receive views.
struct YieldStep { std::string fingerprint; };
using DriverStep = std::variant<core::Decision, YieldStep>;
using DriverStepFn = std::function<core::Result<DriverStep>(
    TaskMachine&, const decision::DecisionInput&, core::SteadyTimePoint)>;

// Dependencies are borrowed and may be called concurrently for different tasks.
// Keep them and this driver alive until scheduler shutdown.
class LoopCore final : public ITaskDriver {
public:
    explicit LoopCore(LoopDependencies dependencies);
    LoopCore(StepDriverDependencies services, DriverStepFn next_step);
    ~LoopCore() override;
    void on_task_event(TaskMachine&, const core::Event&, core::SteadyTimePoint) override;
    bool wants_terminal_event() const noexcept override { return true; }

    // Trusted host entry point after authenticating the approver. The public
    // event carries only the prompt binding and the answer, never its authority.
    bool submit_confirmation(const core::TaskId&, const core::EventId& prompt_id,
                             const core::OperationId&, tool::ConfirmationRecord record);
    void on_scheduled_event(TaskMachine&, const core::Event&, core::SteadyTimePoint,
                            const core::CancelToken& scheduler_cancel) override;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace concrete::runtime
