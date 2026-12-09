#pragma once
#include "ck_test.hpp"
#include "scheduler_test_support.hpp"
#include <concrete/api/agent_runtime.hpp>
#include <concrete/runtime/loop/loop_core.hpp>

namespace mode_test {
using namespace concrete;
using namespace scheduler_test;

struct Policy final : decision::IDecisionPolicy {
    std::function<Decision::Proposal(const decision::DecisionInput&)> choose;
    Result<Decision> decide(const decision::DecisionInput& input) override {
        return Result<Decision>::success({StepId{"open"}, input.task.task().goal_revision,
                                         input.task.task().plan_revision, {}, choose(input)});
    }
};
struct Dispatcher final : IOperationDispatcher {
    std::function<DispatchOutcome(const DispatchRequest&)> submit;
    std::function<void(const OperationId&)> cancel;
    DispatchOutcome dispatch(const DispatchRequest& request, IEventSink&) override { return submit(request); }
    void cancel_operation(const OperationId& id) noexcept override { if (cancel) cancel(id); }
};
inline Observation receipt(const Operation& op, OperationStatus status = OperationStatus::Succeeded) {
    return {op.operation_id, op.task_id, op.goal_revision, op.step_id, status, "raw", {}, {}, {}, false};
}
inline Event completed(Observation obs) {
    Event e = event(obs.task_id, EventKind::OperationCompleted);
    e.operation_id = obs.operation_id;
    e.payload = std::move(obs);
    return e;
}
inline DispatchOutcome sync(const DispatchRequest& r, OperationStatus status = OperationStatus::Succeeded) {
    DispatchOutcome out;
    out.status = DispatchStatus::CompletedSynchronously;
    out.observation = receipt(r.operation, status);
    return out;
}
inline DispatchOutcome accepted() {
    DispatchOutcome out;
    out.status = DispatchStatus::Accepted;
    return out;
}
struct Tools final : IToolSnapshotSource {
    tool::ToolSnapshot snapshot(const TaskSnapshot&) override {
        tool::ToolDescriptor descriptor;
        descriptor.tool_id = "inspect";
        descriptor.tool_version = "v1";
        return tool::ToolSnapshot::create(ToolSnapshotVersion{1}, {descriptor}).value();
    }
};
struct Observer final : api::IOutputObserver {
    std::function<void(const OutputDirective&)> handle;
    void on_directive(const OutputDirective& d) override { handle(d); }
};
inline api::SubmitTaskRequest request(std::string goal, std::optional<ExecutionMode> mode = {}) {
    api::SubmitTaskRequest r;
    r.session_id = SessionId{"session"};
    r.goal.objective = std::move(goal);
    r.requested_mode = mode;
    return r;
}
struct Host {
    ManualExecutor executor;
    SteadyTimePoint now{};
    TaskScheduler scheduler{executor, {[this] { return now; }, false}};
    Dispatcher dispatcher;
    Policy policy;
    Tools tools;
    std::vector<OutputDirective> outputs;
    api::ConfirmationAuthenticator authenticator;
    api::ITaskModeRouter* router = nullptr;
    std::unique_ptr<api::AgentRuntime> agent;
    std::function<void(const OutputDirective&)> output = [this](const OutputDirective& d) {
        outputs.push_back(d);
        agent->emit_output(d);
    };
    LoopCore loop{{policy, dispatcher, scheduler, nullptr, &tools, {}, output}};
    void attach(std::optional<api::ModeDriverBinding> pipeline = {}) {
        agent = std::make_unique<api::AgentRuntime>(api::AgentRuntimeDependencies{
            scheduler, api::bind_mode_driver(loop), pipeline, router,
            [this](const auto& r, const auto& t, auto at) {
                return authenticator ? authenticator(r, t, at) : std::nullopt;
            }, [this] { return now; }});
    }
    void open() { CK_EXPECT_TRUE(agent->set_readiness(api::ReadinessState::CoreReady).ok()); }
    Task task(const TaskId& id) const { auto snap = agent->query_task(id).value(); return snap.task(); }
    ~Host() { if (agent) agent->shutdown(); }
};
inline api::ConfirmationReply reply(const OutputDirective& d, bool approve) {
    auto& fields = *d.payload.get_if<Value::Object>();
    return {d.task_id, *d.operation_id, GoalRevision{1}, EventId{*fields.at("prompt_id").get_if<std::string>()}, approve};
}
inline tool::ConfirmationRecord record(const api::ConfirmationReply& r, const OutputDirective& d, SteadyTimePoint now) {
    auto& fields = *d.payload.get_if<Value::Object>();
    return {"inspect", "v1", *fields.at("arguments_fingerprint").get_if<std::string>(), r.goal_revision,
            "host-principal", r.approved, now + 1s};
}
}  // namespace mode_test
