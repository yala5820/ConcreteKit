#include "mode_test_support.hpp"
#include <concrete/runtime/pipeline/pipeline_runner.hpp>

#include <algorithm>
#include <atomic>

using namespace mode_test;

namespace {
struct Validator final : decision::ICompletionValidator {
    std::function<decision::CompletionCheckResult(const TaskSnapshot&)> check;
    decision::CompletionCheckResult validate(const TaskSnapshot& s, const CompleteProposal&) const override {
        return check(s);
    }
};
struct Hook final : decision::ILifecycleHook {
    int created = 0, decisions = 0, requests = 0, responses = 0, guards = 0, receipts = 0, completions = 0, finished = 0;
    bool deny = false, confirm = false, rewrite = false, veto = false;
    decision::TaskCreatedPatch on_task_created(const TaskSnapshot&) override { ++created; return {}; }
    decision::BeforeDecisionPatch before_decision(const TaskSnapshot&) override { ++decisions; return {}; }
    decision::BeforeInferencePatch before_inference(const TaskSnapshot&, const model::ModelRequest&) override {
        ++requests; return {};
    }
    decision::AfterInferenceOutcome after_inference(const TaskSnapshot&, const model::ModelResponse&) override {
        ++responses; return {"normalized", {}};
    }
    decision::BeforeActionVerdict before_action(const TaskSnapshot&, const tool::ToolCall& call,
                                              const std::optional<tool::ConfirmationRecord>& approval) override {
        ++guards;
        decision::BeforeActionVerdict v;
        v.verdict.kind = tool::GuardVerdictKind::Allow;
        if (deny) v.verdict.kind = tool::GuardVerdictKind::Deny;
        else if (rewrite && call.arguments != Value{"patched"}) v.revised_arguments = "patched";
        else if (confirm && !approval) {
            v.verdict.kind = tool::GuardVerdictKind::RequireConfirmation;
            v.verdict.confirmation_prompt = "Approve current arguments?";
        }
        return v;
    }
    decision::AfterActionPatch after_action(const TaskSnapshot&, const tool::OperationReceipt& receipt,
                                           const std::optional<tool::ModelToolView>&) override {
        ++receipts;
        CK_EXPECT_EQ(receipt.raw_output, Value{"raw"});
        return {{}, "hint"};
    }
    std::optional<decision::CompletionCheckResult> before_task_complete(const TaskSnapshot&, const CompleteProposal&) override {
        ++completions;
        if (veto) return decision::CompletionCheckResult{decision::CompletionStatus::Failed, "domain veto", {}, {}};
        return {};
    }
    void on_task_finished(const TaskSnapshot&, const std::optional<Error>&) override { ++finished; }
};
struct PipelineHost : Host {
    Hook hook, second;
    std::unique_ptr<PipelineRunner> runner;
    void install(PipelineDefinition def, Validator* validator = nullptr, std::size_t bound = 1024) {
        auto timer = [this](const TaskId& id, SteadyTimePoint at, Event e) {
            CK_EXPECT_TRUE(scheduler.schedule_timer(id, at, std::move(e)).ok());
        };
        auto result = PipelineRunner::create({{dispatcher, scheduler, validator, &tools, {&hook, &second}, output, timer},
                                               {std::move(def)}, {}, bound});
        CK_ASSERT_TRUE(result.ok());
        runner = std::move(result).value();
        attach(api::bind_mode_driver(*runner));
        open();
    }
    TaskId start(std::string goal = "inspect") {
        return agent->submit_task(request(std::move(goal), ExecutionMode::Pipeline)).value().task_id;
    }
    ~PipelineHost() { if (agent) agent->shutdown(); }
};
Complete done() { return {CompleteProposal{"done", {}}}; }
}

CK_TEST(Pipeline, DefinitionValidationAndBudgetedMailboxBranches) {
    PipelineHost h;
    PipelineDefinition d{"flow", "a", {}};
    CK_EXPECT_FALSE(d.validate().ok());
    d.steps["a"] = {};
    CK_EXPECT_FALSE(d.validate().ok());
    d.steps["a"] = [](const auto&) -> PipelineStepAction { return TransitionTo{"b", "B"}; };
    d.steps["b"] = [](const auto&) -> PipelineStepAction { return TransitionTo{"a", "A"}; };
    CK_EXPECT_TRUE(d.validate().ok());
    auto duplicate = PipelineRunner::create({{h.dispatcher,h.scheduler}, {d,d}, [](const auto&) { return "flow"; }});
    CK_EXPECT_FALSE(duplicate.ok());
    h.install(std::move(d), nullptr, 6);
    const auto id = h.start();
    CK_ASSERT_TRUE(h.executor.run_one());
    auto t = h.task(id);
    CK_EXPECT_EQ(t.state, TaskState::Waiting);
    CK_EXPECT_EQ(t.usage.steps, 1u);
    CK_EXPECT_EQ(t.facts.at("pipeline.step"), Value{"b"});
    CK_EXPECT_EQ(t.facts.at("pipeline.branch_state"), Value{"B"});
    CK_EXPECT_EQ(t.plan_revision, PlanRevision{2});
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).terminal_error->code, ErrorCode::BudgetExhausted);
    CK_EXPECT_EQ(h.hook.finished, 1);
    auto req = request("small", ExecutionMode::Pipeline);
    req.budget.steps = 1;
    auto second = h.agent->submit_task(req).value().task_id;
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(second).terminal_error->code, ErrorCode::BudgetExhausted);
}

CK_TEST(Pipeline, InferenceBatchAskAndWaitShareReceiptsAndTimers) {
    PipelineHost h;
    PipelineDefinition d{"inspect", "branch", {}};
    d.steps["branch"] = [](const PipelineStepContext& c) -> PipelineStepAction {
        return TransitionTo{c.task.task().goal.objective == "inspect" ? "infer" : "bad", "chosen"};
    };
    d.steps["bad"] = [](const auto&) -> PipelineStepAction { return Fail{{ErrorCode::BackendError, "wrong branch"}}; };
    d.steps["infer"] = [](const PipelineStepContext& c) -> PipelineStepAction {
        CK_EXPECT_EQ(c.branch_state, Value{"chosen"});
        return SubmitOperation{InferProposal{"inspect", {}, {}}, "batch"};
    };
    d.steps["batch"] = [](const PipelineStepContext& c) -> PipelineStepAction {
        CK_EXPECT_EQ(c.last_model_response->text, "normalized");
        return SubmitOperation{BatchProposal{{ToolCallProposal{"inspect", {}, c.tools.version()}, WorkflowProposal{"measure", {}}}}, "ask"};
    };
    d.steps["ask"] = [](const PipelineStepContext& c) -> PipelineStepAction {
        CK_EXPECT_EQ(c.last_tool_result->receipt->raw_output, Value{"raw"});
        CK_EXPECT_EQ(c.task.task().facts.at("loop.batch_results").get_if<Value::Array>()->size(), 2u);
        return SubmitOperation{AskUserProposal{"answer?", {}}, "wait"};
    };
    d.steps["wait"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
        CK_EXPECT_EQ(c.task.task().facts.at("loop.event").get_if<Value::Object>()->at("payload"), Value{"yes"});
        return SubmitOperation{WaitProposal{"ready", Deadline::after(10ms, h.now)}, "done"};
    };
    d.steps["done"] = [](const auto&) -> PipelineStepAction { return done(); };
    h.install(std::move(d));
    Operation pending;
    h.dispatcher.submit = [&](const DispatchRequest& r) {
        if (r.operation.kind == OperationKind::ExecuteTool) {
            pending = r.operation;
            CK_EXPECT_EQ(r.tool_call->trace->trace_id.value, "trace");
            CK_EXPECT_EQ(r.tool_call->trace->operation_id, pending.operation_id);
            return accepted();
        }
        if (r.operation.kind == OperationKind::Infer) {
            CK_EXPECT_EQ(r.model_request->trace->trace_id.value, "trace");
            CK_EXPECT_EQ(r.model_request->trace->task_id, r.operation.task_id);
            auto out = sync(r);
            out.model_response = model::ModelResponse::for_request(*r.model_request);
            out.model_response->metrics.generated_tokens = 3;
            return out;
        }
        return sync(r);
    };
    auto req = request("inspect", ExecutionMode::Pipeline);
    req.trace.emplace();
    req.trace->trace_id = telemetry::TraceId{"trace"};
    req.trace->span_id = telemetry::SpanId{"host"};
    auto id = h.agent->submit_task(req).value().task_id;
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).facts.at("pipeline.step"), Value{"batch"});
    CK_EXPECT_EQ(h.task(id).in_flight.size(), 1u);
    CK_ASSERT_TRUE(h.agent->suspend_task(id).ok());
    CK_ASSERT_TRUE(h.scheduler.post_event(completed(receipt(pending))));
    CK_ASSERT_TRUE(h.scheduler.post_event(completed(receipt(pending))));
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).state, TaskState::Suspended);
    CK_ASSERT_TRUE(h.agent->resume_task(id).ok());
    h.executor.run_all();
    CK_EXPECT_EQ(h.outputs.back().kind, OutputDirectiveKind::UserQuestion);
    CK_ASSERT_TRUE(h.agent->submit_user_input(id, "yes").ok());
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).state, TaskState::Waiting);
    h.now += 10ms;
    h.scheduler.poll_timers(h.now);
    h.executor.run_all();
    auto task = h.task(id);
    CK_EXPECT_EQ(task.state, TaskState::Completed);
    CK_EXPECT_EQ(task.usage.output_tokens, 3u);
    CK_EXPECT_EQ(task.facts.at("pipeline.id"), Value{"inspect"});
    CK_EXPECT_EQ(task.plan_revision, PlanRevision{6});
    for (const auto* hook : {&h.hook,&h.second}) {
        CK_EXPECT_EQ(hook->created, 1);
        CK_EXPECT_EQ(hook->decisions, 6);
        CK_EXPECT_EQ(hook->requests, 1);
        CK_EXPECT_EQ(hook->responses, 1);
        CK_EXPECT_EQ(hook->guards, 1);
        CK_EXPECT_EQ(hook->receipts, 1);
        CK_EXPECT_EQ(hook->completions, 1);
        CK_EXPECT_EQ(hook->finished, 1);
    }
}

CK_TEST(Pipeline, UnknownEffectAndDispatchRejectionTakeExplicitErrorBranch) {
    for (bool unknown : {false, true}) {
        PipelineHost h;
        PipelineDefinition d{"flow", "call", {}};
        auto call = [](const PipelineStepContext& c) { return ToolCallProposal{"inspect","same",c.tools.version()}; };
        d.steps["call"] = [&](const auto& c) -> PipelineStepAction { return SubmitOperation{call(c), "bad", "recover"}; };
        d.steps["recover"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
            if (!unknown) return done();
            CK_EXPECT_EQ(c.last_observation->status, OperationStatus::Unknown);
            return SubmitOperation{call(c), "bad", "finish"};
        };
        d.steps["finish"] = [](const auto&) -> PipelineStepAction { return done(); };
        d.steps["bad"] = [](const auto&) -> PipelineStepAction { return Fail{{ErrorCode::InternalError, "unreachable"}}; };
        h.install(std::move(d));
        int submissions = 0;
        h.dispatcher.submit = [&](const DispatchRequest& r) {
            ++submissions;
            if (unknown) return sync(r, OperationStatus::Unknown);
            DispatchOutcome denied;
            denied.rejection_error = Error{ErrorCode::PermissionDenied, "not submitted"};
            return denied;
        };
        auto id = h.start();
        h.executor.run_all();
        CK_EXPECT_EQ(h.task(id).state, TaskState::Completed);
        CK_EXPECT_EQ(submissions, 1);
    }
}

CK_TEST(Pipeline, CompletionRecoveryAndHookVetoAreMonotonic) {
    for (bool veto : {false,true}) {
        PipelineHost h;
        Validator v;
        int checks = 0, recovery = 0;
        v.check = [&](const TaskSnapshot&) {
            if (++checks == 1) return decision::CompletionCheckResult{decision::CompletionStatus::NeedsMoreWork, "sample", {"sample"}, {}};
            return decision::CompletionCheckResult{decision::CompletionStatus::Satisfied, {}, {}, {}};
        };
        h.second.veto = veto;
        PipelineDefinition d{"flow", "first", {}};
        d.steps["first"] = [](const auto&) -> PipelineStepAction { return Complete{{"ok", {}}, "sample"}; };
        d.steps["sample"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
            ++recovery;
            CK_EXPECT_EQ(c.task.task().facts.at("loop.missing_evidence"), Value{Value::Array{"sample"}});
            return done();
        };
        h.install(std::move(d), &v);
        auto id = h.start();
        h.executor.run_all();
        CK_EXPECT_EQ(h.task(id).state, veto ? TaskState::Failed : TaskState::Completed);
        CK_EXPECT_EQ(recovery, veto ? 0 : 1);
        CK_EXPECT_EQ(h.hook.finished, 1);
    }
}

CK_TEST(Pipeline, ApprovalUsesRewrittenArgumentsAndRechecksBothGuards) {
    for (bool backend_prompt : {false,true}) for (bool changed : {false,true}) {
        PipelineHost h;
        h.hook.rewrite = true;
        h.hook.confirm = !backend_prompt;
        PipelineDefinition d{"flow", "act", {}};
        d.steps["act"] = [](const PipelineStepContext& c) -> PipelineStepAction {
            return SubmitOperation{ToolCallProposal{"inspect", "original", c.tools.version()}, "done", "failed"};
        };
        d.steps["done"] = [](const auto&) -> PipelineStepAction { return done(); };
        d.steps["failed"] = [](const auto&) -> PipelineStepAction { return Fail{{ErrorCode::GuardRejected, "site changed"}}; };
        h.install(std::move(d));
        int executions = 0;
        h.dispatcher.submit = [&](const DispatchRequest& r) {
            CK_EXPECT_EQ(r.tool_call->arguments, Value{"patched"});
            if (backend_prompt && !r.confirmation) {
                DispatchOutcome out;
                out.status = DispatchStatus::ConfirmationRequired;
                out.confirmation_prompt = tool::ConfirmationPromptInfo{"site","approve?","bound",r.operation.goal_revision,r.tool_call->tool_snapshot_version};
                return out;
            }
            CK_EXPECT_TRUE(r.confirmation);
            ++executions;
            return sync(r);
        };
        auto id = h.start();
        h.executor.run_all();
        const auto prompt = h.outputs.back();
        CK_ASSERT_EQ(prompt.kind, OutputDirectiveKind::ConfirmationPrompt);
        h.authenticator = [&](const auto& r, const auto&, auto now) { return record(r, prompt, now); };
        h.hook.deny = changed;  // Second guard still allows.
        if (backend_prompt) {
            CK_ASSERT_TRUE(h.agent->suspend_task(id).ok());
            h.executor.run_all();
        }
        CK_ASSERT_TRUE(h.agent->submit_confirmation(reply(prompt,true)).ok());
        h.executor.run_all();
        if (backend_prompt) {
            CK_EXPECT_EQ(h.task(id).state, TaskState::Suspended);
            CK_ASSERT_TRUE(h.agent->resume_task(id).ok());
            h.executor.run_all();
        }
        CK_EXPECT_EQ(executions, changed ? 0 : 1);
        CK_EXPECT_EQ(h.task(id).state, changed ? TaskState::Failed : TaskState::Completed);
        CK_EXPECT_EQ(h.hook.finished, 1);
    }
}

CK_TEST(Pipeline, GoalReplacementCancellationAndLateAudit) {
    for (bool replace : {false, true}) {
        PipelineHost h;
        int calls = 0, cancellations = 0;
        Operation pending;
        PipelineDefinition d{"flow", "entry", {}};
        d.steps["entry"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
            ++calls;
            if (c.task.task().goal.objective == "replacement") {
                CK_EXPECT_FALSE(c.last_observation);
                CK_EXPECT_EQ(c.branch_state, Value{});
                return done();
            }
            return SubmitOperation{WorkflowProposal{"work",{}}, "unexpected"};
        };
        d.steps["unexpected"] = [](const auto&) -> PipelineStepAction { return Fail{{ErrorCode::InternalError, "stale branch"}}; };
        h.install(std::move(d));
        h.dispatcher.submit = [&](const DispatchRequest& r) { pending = r.operation; return accepted(); };
        h.dispatcher.cancel = [&](const auto& id) { CK_EXPECT_EQ(id, pending.operation_id); ++cancellations; };
        auto id = h.start();
        h.executor.run_all();
        if (replace) {
            CK_ASSERT_TRUE(h.agent->update_goal({id, {"replacement",{},{}}, GoalRevision{1}}).ok());
        } else {
            CK_ASSERT_TRUE(h.agent->cancel_task(id).ok());
        }
        h.executor.run_all();
        CK_EXPECT_TRUE(pending.cancel_token.is_cancelled());
        CK_EXPECT_EQ(cancellations, 1);
        CK_ASSERT_TRUE(h.scheduler.post_event(completed(receipt(pending))));
        h.executor.run_all();
        auto t = h.task(id);
        CK_EXPECT_EQ(t.state, replace ? TaskState::Completed : TaskState::Cancelled);
        CK_EXPECT_TRUE(t.last_observation->is_late);
        CK_EXPECT_TRUE(t.in_flight.empty());
        CK_EXPECT_EQ(calls, replace ? 2 : 1);
        CK_EXPECT_EQ(h.hook.finished, 1);
        CK_EXPECT_EQ(std::count_if(h.outputs.begin(), h.outputs.end(), [](const auto& d) {
            return d.kind == OutputDirectiveKind::TaskFinished;
        }), 1);
    }
}

CK_TEST(Pipeline, DelegatesJoinsAndCancelsAcrossBothModeBoundaries) {
    for (auto parent_mode : {ExecutionMode::Pipeline, ExecutionMode::Loop}) for (bool cancel : {false,true}) {
        PipelineHost h;
        const auto child_mode = parent_mode == ExecutionMode::Pipeline ? ExecutionMode::Loop : ExecutionMode::Pipeline;
        DelegateProposal delegation;
        delegation.goals = {{"child", {}, {}}};
        delegation.target_mode = child_mode;
        delegation.child_budget.steps = 100;
        auto check_join = [](const OperationStatus status, const Value& payload) {
            CK_EXPECT_EQ(status, OperationStatus::Succeeded);
            CK_EXPECT_EQ(payload.get_if<Value::Object>()->at("succeeded"), Value{true});
        };
        PipelineDefinition d{"flow", "entry", {}};
        d.steps["entry"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
            if (!c.task.task().parent_task_id) return SubmitOperation{delegation, "joined"};
            if (cancel) return SubmitOperation{WaitProposal{}, "joined"};
            return done();
        };
        d.steps["joined"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
            check_join(c.last_observation->status, c.last_observation->output);
            return done();
        };
        h.install(std::move(d));
        h.policy.choose = [&](const decision::DecisionInput& in) -> Decision::Proposal {
            if (in.task.task().parent_task_id) {
                if (cancel) return WaitProposal{};
                return CompleteProposal{"complete",{}};
            }
            if (!in.last_observation) return delegation;
            check_join(in.last_observation->status, in.last_observation->output);
            return CompleteProposal{"joined",{}};
        };
        TaskId child;
        h.dispatcher.submit = [&](const DispatchRequest& r) {
            child = h.agent->spawn_subtasks(r.operation, std::get<DelegateProposal>(r.proposal)).value().front();
            return accepted();
        };
        auto req = request("parent", parent_mode);
        req.allow_cloud_upload = true;
        req.budget.steps = 6;
        req.budget.delegation_depth = 1;
        req.budget.subtasks = 1;
        auto id = h.agent->submit_task(req).value().task_id;
        h.executor.run_all();
        auto c = h.task(child);
        CK_EXPECT_EQ(c.parent_task_id, id);
        CK_EXPECT_EQ(c.mode, child_mode);
        CK_EXPECT_EQ(c.budget.delegation_depth, 0u);
        CK_EXPECT_EQ(c.budget.steps, 5u);
        CK_EXPECT_TRUE(c.allow_cloud_upload);
        if (cancel) {
            CK_EXPECT_EQ(c.state, TaskState::Waiting);
            CK_EXPECT_EQ(h.task(id).state, TaskState::Waiting);
            CK_ASSERT_TRUE(h.agent->cancel_task(id).ok());
            h.executor.run_all();
            CK_EXPECT_EQ(h.task(child).cancel_reason, CancelReason::ParentCancelled);
        }
        CK_EXPECT_EQ(h.task(id).state, cancel ? TaskState::Cancelled : TaskState::Completed);
        CK_EXPECT_EQ(h.task(child).state, cancel ? TaskState::Cancelled : TaskState::Completed);
        CK_EXPECT_TRUE(h.task(id).in_flight.empty());
        CK_EXPECT_EQ(h.hook.finished, 1);
    }
}

CK_TEST(Pipeline, SharedRunnerExecutesIndependentStrandsConcurrently) {
    ThreadPoolExecutor executor(4);
    TaskScheduler scheduler(executor, manual_time());
    Dispatcher backend;
    Latch overlap, done_all;
    std::atomic<int> entered{0}, finished{0}, errors{0};
    PipelineDefinition d{"concurrent", "start", {}};
    d.steps["start"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
        if (++entered == 2) overlap.signal();
        if (!overlap.wait()) ++errors;
        return TransitionTo{"finish", c.task.task().task_id.value};
    };
    d.steps["finish"] = [&](const PipelineStepContext& c) -> PipelineStepAction {
        if (c.branch_state != Value{c.task.task().task_id.value}) ++errors;
        return done();
    };
    auto runner = PipelineRunner::create({{backend, scheduler, nullptr, nullptr, {}, [&](const OutputDirective& out) {
        if (out.kind == OutputDirectiveKind::TaskFinished && ++finished == 24) done_all.signal();
    }}, {std::move(d)}}).value();
    for (int i=0; i<24; ++i) {
        auto p = params(std::to_string(i));
        p.mode = ExecutionMode::Pipeline;
        CK_EXPECT_TRUE(scheduler.submit_tasks({{std::move(p), *runner}}).ok());
    }
    CK_EXPECT_TRUE(done_all.wait());
    scheduler.shutdown();
    CK_EXPECT_EQ(entered.load(), 24);
    CK_EXPECT_EQ(errors.load(), 0);
}

CK_TEST(Pipeline, AutomaticSelectionUsesChildGoalsAndParentContext) {
    struct Router final : api::ITaskModeRouter {
        ExecutionMode select(const api::SubmitTaskRequest& r, const TaskSnapshot* parent) const override {
            if (r.requested_mode) return *r.requested_mode;
            return parent && r.goal.objective == "fixed" ? ExecutionMode::Pipeline : ExecutionMode::Loop;
        }
    } router;
    PipelineHost h;
    h.router = &router;
    PipelineDefinition d{"fixed", "entry", {}};
    d.steps["entry"] = [](const auto&) -> PipelineStepAction { return done(); };
    h.install(std::move(d));
    h.policy.choose = [](const decision::DecisionInput& in) -> Decision::Proposal {
        if (in.last_observation || in.task.task().parent_task_id) return CompleteProposal{"done",{}};
        DelegateProposal p;
        p.goals = {{"fixed",{},{}},{"open",{},{}}};
        return p;
    };
    std::vector<TaskId> children;
    h.dispatcher.submit = [&](const DispatchRequest& r) {
        children = h.agent->spawn_subtasks(r.operation, std::get<DelegateProposal>(r.proposal), std::nullopt).value();
        return accepted();
    };
    auto root = h.agent->submit_task(request("parent")).value().task_id;
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(root).state, TaskState::Completed);
    CK_ASSERT_EQ(children.size(), 2u);
    CK_EXPECT_EQ(h.task(children[0]).mode, ExecutionMode::Pipeline);
    CK_EXPECT_EQ(h.task(children[1]).mode, ExecutionMode::Loop);
}

CK_TEST(Pipeline, ExternalCancelSettlesUnsubmittedConfirmationWithoutBackendCancel) {
    PipelineHost h;
    PipelineDefinition d{"flow", "call", {}};
    d.steps["call"] = [](const PipelineStepContext& c) -> PipelineStepAction {
        return SubmitOperation{ToolCallProposal{"inspect", {}, c.tools.version()}, "done"};
    };
    d.steps["done"] = [](const auto&) -> PipelineStepAction { return done(); };
    h.install(std::move(d));
    int cancellations = 0;
    h.dispatcher.cancel = [&](const auto&) { ++cancellations; };
    h.dispatcher.submit = [](const DispatchRequest& r) {
        DispatchOutcome out;
        out.status = DispatchStatus::ConfirmationRequired;
        out.confirmation_prompt = tool::ConfirmationPromptInfo{"site","approve?","bound",r.operation.goal_revision,
                                                                r.tool_call->tool_snapshot_version};
        return out;
    };
    auto id = h.start();
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).in_flight.size(), 1u);
    CK_ASSERT_TRUE(h.agent->cancel_task(id).ok());
    h.executor.run_all();
    const auto t = h.task(id);
    CK_EXPECT_EQ(t.state, TaskState::Cancelled);
    CK_EXPECT_TRUE(t.in_flight.empty());
    CK_EXPECT_EQ(t.last_observation->status, OperationStatus::Cancelled);
    CK_EXPECT_EQ(cancellations, 0);
    CK_EXPECT_EQ(h.hook.finished, 1);
}

CK_TEST(Pipeline, ReconciliationDoesNotAnswerUserQuestion) {
    PipelineHost h;
    PipelineDefinition d{"inspection", "effect", {}};
    d.steps["effect"] = [](const PipelineStepContext& c) -> PipelineStepAction {
        return SubmitOperation{ToolCallProposal{"inspect", {}, c.tools.version()}, "done", "question"};
    };
    d.steps["question"] = [](const auto&) -> PipelineStepAction {
        return SubmitOperation{AskUserProposal{"continue after verification?", {}}, "done"};
    };
    d.steps["done"] = [](const auto&) -> PipelineStepAction { return done(); };
    h.install(std::move(d));
    Operation op;
    h.dispatcher.submit = [&](const DispatchRequest& r) { op = r.operation; return sync(r, OperationStatus::Unknown); };
    auto id = h.start();
    h.executor.run_all();
    CK_EXPECT_EQ(h.outputs.back().kind, OutputDirectiveKind::UserQuestion);
    CK_ASSERT_TRUE(h.scheduler.post_event(completed(receipt(op))));
    h.executor.run_all();
    CK_ASSERT_EQ(h.task(id).state, TaskState::Waiting);
    CK_EXPECT_EQ(h.hook.receipts, 2);
    CK_ASSERT_TRUE(h.agent->submit_user_input(id, "continue").ok());
    h.executor.run_all();
    CK_EXPECT_EQ(h.task(id).state, TaskState::Completed);
}
