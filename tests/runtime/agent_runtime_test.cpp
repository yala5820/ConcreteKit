#include "mode_test_support.hpp"

#include <atomic>
#include <thread>

using namespace mode_test;

CK_TEST(AgentRuntime, ReadinessRoutingGoalAndInteractionThroughFrozenInterface) {
    Host h;
    h.attach();
    api::IAgentEngine& engine = *h.agent;
    auto req = request("open");
    CK_EXPECT_EQ(engine.readiness(), api::ReadinessState::Uninitialized);
    CK_EXPECT_FALSE(engine.submit_task(req).ok());
    h.open();
    auto missing = engine.submit_task(request("fixed", ExecutionMode::Pipeline));
    CK_ASSERT_TRUE(!missing.ok());
    CK_EXPECT_EQ(missing.error().code, ErrorCode::ResourceUnavailable);
    CK_EXPECT_EQ(missing.error().source, "agent_runtime.unsupported_mode");
    h.policy.choose = [](const decision::DecisionInput& in) -> Decision::Proposal {
        auto it = in.task.task().facts.find("loop.event");
        if (it != in.task.task().facts.end()) {
            const auto& value = it->second.get_if<Value::Object>()->at("payload");
            if (value == Value{"answer"}) return CompleteProposal{"finished", {}};
        }
        return AskUserProposal{"question", {}};
    };
    bool saw_terminal = false;
    auto observer = std::make_shared<Observer>();
    std::weak_ptr<Observer> retained = observer;
    observer->handle = [&](const OutputDirective& d) {
        CK_EXPECT_TRUE(engine.query_task(d.task_id).ok());
        if (d.kind == OutputDirectiveKind::TaskFinished) {
            saw_terminal = true;
            CK_EXPECT_FALSE(retained.expired());
        }
    };
    const auto id = engine.submit_task(req, observer).value().task_id;
    observer.reset();
    h.executor.run_all();
    CK_EXPECT_FALSE(retained.expired());
    CK_EXPECT_EQ(h.task(id).mode, ExecutionMode::Loop);
    CK_EXPECT_EQ(h.task(id).state, TaskState::Waiting);
    CK_EXPECT_EQ(engine.update_goal({id, {"updated", {}, {}}, GoalRevision{1}}).value(), GoalRevision{2});
    CK_EXPECT_EQ(engine.update_goal({id, {"stale", {}, {}}, GoalRevision{1}}).error().code, ErrorCode::VersionMismatch);
    h.executor.run_all();
    CK_ASSERT_TRUE(engine.suspend_task(id).ok());
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).state, TaskState::Suspended);
    CK_ASSERT_TRUE(engine.resume_task(id).ok());
    h.executor.run_all();
    CK_ASSERT_TRUE(engine.submit_user_input(id, "answer").ok());
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).state, TaskState::Completed);
    CK_EXPECT_TRUE(saw_terminal);
    CK_EXPECT_TRUE(retained.expired());
    for (auto ready : {api::ReadinessState::ModelReady, api::ReadinessState::ServiceReady}) {
        CK_EXPECT_TRUE(h.agent->set_readiness(ready).ok());
        CK_EXPECT_TRUE(engine.submit_task(req).ok());
    }
    CK_ASSERT_TRUE(h.agent->set_readiness(api::ReadinessState::Stopping).ok());
    CK_EXPECT_FALSE(engine.submit_task(req).ok());
    h.agent->shutdown();
    CK_EXPECT_EQ(engine.readiness(), api::ReadinessState::Stopped);
    CK_EXPECT_FALSE(engine.submit_task(req).ok());
}

CK_TEST(AgentRuntime, ObserverCanCancelFromItsOwnStrand) {
    Host h;
    h.attach();
    h.open();
    int finished = 0;
    h.policy.choose = [](const auto&) -> Decision::Proposal { return WaitProposal{}; };
    auto obs = std::make_shared<Observer>();
    obs->handle = [&](const OutputDirective& d) {
        if (d.kind == OutputDirectiveKind::StatusUpdate) CK_EXPECT_TRUE(h.agent->cancel_task(d.task_id).ok());
        if (d.kind == OutputDirectiveKind::TaskFinished) ++finished;
    };
    auto id = h.agent->submit_task(request("cancel"), obs).value().task_id;
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).cancel_reason, CancelReason::UserRequested);
    CK_EXPECT_EQ(finished, 1);
}

CK_TEST(AgentRuntime, ConfirmationAuthenticatesAndValidatesBoundReply) {
    for (bool approve : {false, true}) {
        Host h;
        h.attach();
        h.open();
        h.policy.choose = [](const decision::DecisionInput& in) -> Decision::Proposal {
            if (in.last_observation) return CompleteProposal{"executed", {}};
            if (in.task.task().facts.count("loop.rejection")) return FailProposal{{ErrorCode::GuardRejected,"declined"}};
            return ToolCallProposal{"inspect", "args", in.tools.version()};
        };
        int executions = 0;
        h.dispatcher.submit = [&](const DispatchRequest& r) {
            if (r.confirmation) {
                CK_EXPECT_EQ(r.confirmation->approved_by, "host-principal");
                ++executions;
                return sync(r);
            }
            DispatchOutcome out;
            out.status = DispatchStatus::ConfirmationRequired;
            out.confirmation_prompt = tool::ConfirmationPromptInfo{"guard", "approve?", "site",
                r.operation.goal_revision, r.tool_call->tool_snapshot_version};
            return out;
        };
        auto id = h.agent->submit_task(request("confirm")).value().task_id;
        h.executor.run_all();
        const auto prompt = h.outputs.back();
        auto answer = reply(prompt, approve);
        CK_EXPECT_EQ(h.agent->submit_confirmation(answer).error().code, ErrorCode::Unauthorized);
        bool wrong = true;
        h.authenticator = [&](const auto& r, const auto&, auto now) {
            auto bound = record(r, prompt, now);
            if (wrong) bound.arguments_fingerprint = "other action";
            return bound;
        };
        CK_EXPECT_EQ(h.agent->submit_confirmation(answer).error().code, ErrorCode::GuardRejected);
        wrong = false;
        auto forged = answer;
        forged.operation_id = OperationId{"wrong"};
        CK_EXPECT_FALSE(h.agent->submit_confirmation(forged).ok());
        CK_ASSERT_TRUE(h.agent->submit_confirmation(answer).ok());
        CK_EXPECT_FALSE(h.agent->submit_confirmation(answer).ok());
        h.executor.run_all();
        CK_EXPECT_EQ(executions, approve ? 1 : 0);
        CK_EXPECT_EQ(h.task(id).state, approve ? TaskState::Completed : TaskState::Failed);
    }
}

CK_TEST(AgentRuntime, DelegateAdmissionIsAtomicAndCapsLoopChildren) {
    Host h;
    h.attach();
    h.open();
    std::vector<TaskId> children;
    h.policy.choose = [](const decision::DecisionInput& in) -> Decision::Proposal {
        if (in.task.task().parent_task_id && in.task.task().goal.objective == "wait") return WaitProposal{};
        DelegateProposal p;
        p.goals = {{"wait", {}, {}}, {"nested", {}, {}}};
        p.child_budget.steps = 99;
        p.child_budget.output_tokens = 2;
        return p;
    };
    h.dispatcher.submit = [&](const DispatchRequest& r) {
        auto p = std::get<DelegateProposal>(r.proposal);
        if (!r.task.task().parent_task_id) {
            auto too_many = p;
            too_many.goals.push_back({});
            CK_EXPECT_EQ(h.agent->spawn_subtasks(r.operation, too_many).error().code, ErrorCode::BudgetExhausted);
            CK_EXPECT_EQ(h.task(r.operation.task_id).usage.subtasks, 0u);
            children = h.agent->spawn_subtasks(r.operation, p).value();
        } else {
            CK_EXPECT_EQ(h.agent->spawn_subtasks(r.operation, p).error().code, ErrorCode::BudgetExhausted);
        }
        return accepted();
    };
    auto req = request("parent");
    req.budget.steps = 8;
    req.budget.total_tokens = 30;
    req.budget.delegation_depth = 1;
    req.budget.subtasks = 2;
    req.deadline = Deadline::after(1s, h.now);
    const auto id = h.agent->submit_task(req).value().task_id;
    h.executor.run_all();
    CK_ASSERT_EQ(children.size(), 2u);
    for (const auto& child : children) {
        auto t = h.task(child);
        CK_EXPECT_EQ(t.parent_task_id, id);
        CK_EXPECT_EQ(t.budget.steps, 7u);
        CK_EXPECT_EQ(t.budget.total_tokens, 30u);
        CK_EXPECT_EQ(t.budget.output_tokens, 2u);
        CK_EXPECT_EQ(t.budget.delegation_depth, 0u);
        CK_EXPECT_FALSE(t.allow_cloud_upload);
        CK_EXPECT_EQ(t.deadline.remaining(h.now), req.deadline.remaining(h.now));
        CK_EXPECT_EQ(t.state, TaskState::Waiting);
    }
    CK_EXPECT_EQ(h.task(id).usage.subtasks, 2u);
    CK_ASSERT_TRUE(h.agent->cancel_task(id).ok());
    h.executor.run_all();
    for (const auto& child : children) CK_EXPECT_EQ(h.task(child).cancel_reason, CancelReason::ParentCancelled);
}

CK_TEST(AgentRuntime, ConcurrentObserversCanQueryAndCancelDuringIntakeAndShutdown) {
    ThreadPoolExecutor executor(4);
    TaskScheduler scheduler(executor, manual_time());
    std::unique_ptr<api::AgentRuntime> engine;
    Policy policy;
    Dispatcher dispatcher;
    policy.choose = [](const auto&) -> Decision::Proposal { return WaitProposal{}; };
    LoopCore loop{{policy, dispatcher, scheduler, nullptr, nullptr, {}, [&](const auto& d) { engine->emit_output(d); }}};
    engine = std::make_unique<api::AgentRuntime>(api::AgentRuntimeDependencies{scheduler, api::bind_mode_driver(loop)});
    CK_ASSERT_TRUE(engine->set_readiness(api::ReadinessState::CoreReady).ok());
    std::atomic<int> accepted_tasks{0}, finished{0}, errors{0};
    auto observer = std::make_shared<Observer>();
    Latch first, release;
    observer->handle = [&](const OutputDirective& d) {
        if (!engine->query_task(d.task_id).ok()) ++errors;
        if (d.kind == OutputDirectiveKind::StatusUpdate) {
            first.signal();
            (void)engine->cancel_task(d.task_id);
        }
        if (d.kind == OutputDirectiveKind::TaskFinished) ++finished;
    };
    auto submit = [&] {
        auto result = engine->submit_task(request("work"), observer);
        if (result.ok()) ++accepted_tasks;
        else if (result.error().code != ErrorCode::ResourceUnavailable) ++errors;
    };
    submit();
    CK_EXPECT_TRUE(first.wait());
    std::vector<std::thread> producers;
    for (int i = 0; i < 4; ++i) producers.emplace_back([&] {
        submit();
        if (!release.wait()) ++errors;
        for (int j = 0; j < 12; ++j) submit();
    });
    release.signal();
    engine->shutdown();
    for (auto& thread : producers) thread.join();
    CK_EXPECT_EQ(engine->readiness(), api::ReadinessState::Stopped);
    CK_EXPECT_EQ(finished.load(), accepted_tasks.load());
    CK_EXPECT_EQ(errors.load(), 0);
}
