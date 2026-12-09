#include <concrete/runtime/loop/loop_core.hpp>
#include "scheduler_test_support.hpp"
#include "ck_test.hpp"

#include <atomic>

using namespace scheduler_test;
using namespace concrete;

namespace {
using Input = decision::DecisionInput;
using Choice = Result<Decision>;

Choice choose(const Input& input, Decision::Proposal proposal) {
    return Choice::success({StepId{"step"}, input.task.task().goal_revision,
        input.task.task().plan_revision, {}, std::move(proposal)});
}
struct Policy final : decision::IDecisionPolicy {
    std::function<Choice(const Input&)> fn;
    Choice decide(const Input& in) override { return fn(in); }
};
struct Dispatcher final : IOperationDispatcher {
    std::function<DispatchOutcome(const DispatchRequest&, IEventSink&)> fn;
    std::vector<OperationId> cancelled;
    DispatchOutcome dispatch(const DispatchRequest& r, IEventSink& sink) override { return fn(r, sink); }
    void cancel_operation(const OperationId& id) noexcept override { cancelled.push_back(id); }
};
struct Tools final : IToolSnapshotSource {
    int version = 5;
    tool::ToolSnapshot snapshot(const TaskSnapshot&) override {
        tool::ToolDescriptor descriptor;
        descriptor.tool_id = "read";
        descriptor.tool_version = "v1";
        return tool::ToolSnapshot::create(ToolSnapshotVersion{static_cast<unsigned>(version)}, {descriptor}).value();
    }
};
struct Checks final : decision::ICompletionValidator {
    std::function<decision::CompletionCheckResult(const TaskSnapshot&)> fn;
    decision::CompletionCheckResult validate(const TaskSnapshot& s, const CompleteProposal&) const override {
        return fn ? fn(s) : decision::CompletionCheckResult{decision::CompletionStatus::Satisfied, {}, {}, {}};
    }
};
struct Hooks final : decision::ILifecycleHook {
    int created = 0, before = 0, inferred = 0, responses = 0, actions = 0, receipts = 0, completed = 0, finished = 0;
    bool require_confirmation = false, deny = false, rewrite = false, reject_model = false;
    std::string last_receipt_version;
    std::optional<decision::CompletionCheckResult> completion_verdict;
    decision::TaskCreatedPatch on_task_created(const TaskSnapshot&) override {
        ++created; return {{{"domain", "inspection"}, {"runtime.owner", "bad"}}, {{"region", "local"}}};
    }
    decision::BeforeDecisionPatch before_decision(const TaskSnapshot&) override {
        ++before; return {{}, {}, "inspect"};
    }
    decision::BeforeInferencePatch before_inference(const TaskSnapshot&, const model::ModelRequest&) override {
        ++inferred;
        model::Message m;
        m.content.push_back(model::TextPart{"hint"});
        return {{m}, {}};
    }
    decision::AfterInferenceOutcome after_inference(const TaskSnapshot&, const model::ModelResponse&) override {
        ++responses;
        if (reject_model) return {{}, Error{ErrorCode::GuardRejected, "invalid model output"}};
        return {"normalized", {}};
    }
    decision::BeforeActionVerdict before_action(const TaskSnapshot&, const tool::ToolCall& call,
            const std::optional<tool::ConfirmationRecord>& record) override {
        ++actions;
        decision::BeforeActionVerdict verdict;
        if (deny) verdict.verdict.kind = tool::GuardVerdictKind::Deny;
        else if (rewrite && call.arguments != Value{"revised"}) verdict.revised_arguments = "revised";
        else if (require_confirmation && !record) {
            verdict.verdict.kind = tool::GuardVerdictKind::RequireConfirmation;
            verdict.verdict.confirmation_prompt = "Approve read?";
        }
        return verdict;
    }
    decision::AfterActionPatch after_action(const TaskSnapshot&, const tool::OperationReceipt& receipt,
            const std::optional<tool::ModelToolView>&) override {
        last_receipt_version = receipt.tool_version;
        ++receipts; return {{ArtifactId{"extra"}}, "display"};
    }
    std::optional<decision::CompletionCheckResult> before_task_complete(const TaskSnapshot&, const CompleteProposal&) override {
        ++completed; return completion_verdict;
    }
    void on_task_finished(const TaskSnapshot& s, const std::optional<Error>&) override {
        ++finished; CK_EXPECT_TRUE(is_terminal(s.task().state));
    }
};

Observation receipt(const Operation& op, OperationStatus status = OperationStatus::Succeeded) {
    return {op.operation_id, op.task_id, op.goal_revision, op.step_id, status, "raw", {}, {}, {}, false};
}
Event event_for_receipt(Observation obs) {
    Event e = event(obs.task_id, EventKind::OperationCompleted);
    e.operation_id = obs.operation_id;
    e.payload = std::move(obs);
    return e;
}
DispatchOutcome sync(const DispatchRequest& r) {
    DispatchOutcome result;
    result.status = DispatchStatus::CompletedSynchronously;
    result.observation = receipt(r.operation);
    return result;
}
struct Fixture {
    ManualExecutor executor;
    SteadyTimePoint clock{};
    TaskScheduler scheduler{executor, {[this] { return clock; }, false}};
    Policy policy;
    Dispatcher dispatcher;
    Tools tools;
    Checks checks;
    Hooks hooks;
    std::vector<OutputDirective> output;
    TaskId id{"task"};
    LoopCore loop;
    explicit Fixture(bool bind_tool_snapshots = true)
        : loop({policy, dispatcher, scheduler, &checks, bind_tool_snapshots ? &tools : nullptr, {nullptr, &hooks},
                [this](const OutputDirective& d) { output.push_back(d); },
                [this](const TaskId& t, SteadyTimePoint due, Event e) {
                    CK_EXPECT_TRUE(scheduler.schedule_timer(t, due, std::move(e)).ok());
                }}) {}
    ~Fixture() { scheduler.shutdown(); }
    void start(TaskCreateParams p = params("task")) {
        p.initial_facts["runtime.owner"] = "host";
        CK_ASSERT_TRUE(scheduler.register_task(std::move(p), loop).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(id, EventKind::TaskSubmitted)));
    }
    Task snapshot() { const auto snap = scheduler.query_task(id).value(); return snap.task(); }
    const Value::Object& prompt_fields() { return *output.back().payload.get_if<Value::Object>(); }
    tool::ConfirmationRecord record(bool approved) {
        return {"read", "v1", *prompt_fields().at("arguments_fingerprint").get_if<std::string>(), GoalRevision{1},
            "authenticated-host", approved, clock + 1s};
    }
    bool reply(tool::ConfirmationRecord record) {
        return loop.submit_confirmation(id, EventId{*prompt_fields().at("prompt_id").get_if<std::string>()},
                                        *output.back().operation_id, std::move(record));
    }
};
}

CK_TEST(LoopCore, SynchronousInferenceAndAcceptedToolReturnOnlyThroughMailbox) {
    Fixture f;
    int steps = 0;
    Operation tool_op;
    f.policy.fn = [&](const Input& in) {
        CK_EXPECT_EQ(in.task.task().facts.at("runtime.owner"), Value{"host"});
        CK_EXPECT_EQ(in.task.task().facts.at("domain"), Value{"inspection"});
        CK_EXPECT_EQ(in.task.task().facts.at("loop.domain_hint"), Value{"inspect"});
        if (++steps == 1) return choose(in, InferProposal{"inspect", {}, {}});
        if (steps == 2) {
            CK_EXPECT_TRUE(in.model_response);
            CK_EXPECT_EQ(in.model_response->text, "normalized");
            return choose(in, ToolCallProposal{"read", "original", in.tools.version(), "call-A", in.model_response->operation_id});
        }
        CK_EXPECT_EQ(in.last_observation->output, Value{"raw"});
        CK_EXPECT_EQ(in.last_tool_result->receipt->raw_output, Value{"raw"});
        CK_EXPECT_EQ(in.last_tool_result->model_view->rendered_content, "display-only");
        return choose(in, CompleteProposal{"done", {}});
    };
    std::shared_ptr<DispatchEvidence> async_evidence;
    f.hooks.rewrite = true;
    f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
        CK_EXPECT_EQ(r.task.task().in_flight.size(), 1u);
        if (r.model_request) {
            CK_EXPECT_TRUE(r.inference_input_modified);
            CK_EXPECT_FALSE(r.model_request->messages.empty());
            auto result = sync(r);
            result.model_response = model::ModelResponse::for_request(*r.model_request);
            result.model_response->metrics.prompt_tokens = 4;
            result.model_response->metrics.generated_tokens = 2;
            return result;
        }
        CK_EXPECT_EQ(r.operation.arguments, Value{"revised"});
        CK_EXPECT_EQ(r.model_call_id, "call-A");
        CK_EXPECT_TRUE(r.source_inference_operation_id);
        tool_op = r.operation;
        async_evidence = r.evidence;
        DispatchOutcome accepted;
        accepted.status = DispatchStatus::Accepted;
        return accepted;
    };
    f.start();
    CK_ASSERT_TRUE(f.executor.run_one());
    CK_EXPECT_EQ(steps, 1);
    CK_EXPECT_EQ(f.snapshot().state, TaskState::Waiting);
    CK_ASSERT_TRUE(f.executor.run_one());
    CK_EXPECT_EQ(steps, 2);
    f.executor.run_all();
    CK_EXPECT_EQ(f.snapshot().in_flight[0].status, OperationStatus::Accepted);
    tool::ToolExecutionResult evidence;
    evidence.status = tool::ToolInvocationStatus::Executed;
    evidence.receipt = tool::OperationReceipt{tool_op.operation_id, "call-A", "read", "v1",
        OperationStatus::Succeeded, "raw", {}, {}, {}, true};
    evidence.model_view = tool::ModelToolView{"call-A", "read", "display-only", {}, false, false, {}};
    async_evidence->publish(OperationStatus::Succeeded, {evidence, {}});
    CK_ASSERT_TRUE(f.scheduler.post_event(event_for_receipt(receipt(tool_op))));
    f.executor.run_all();
    const auto done = f.snapshot();
    CK_EXPECT_EQ(done.state, TaskState::Completed);
    for (const auto& output : f.output) CK_EXPECT_EQ(output.session_id, done.session_id);
    CK_EXPECT_EQ(done.usage.input_tokens, 4u);
    CK_EXPECT_EQ(done.usage.output_tokens, 2u);
    CK_EXPECT_EQ(done.usage.inferences, 1u);
    CK_EXPECT_EQ(f.hooks.actions, 2);
    CK_EXPECT_EQ(f.hooks.inferred, 1);
    CK_EXPECT_EQ(f.hooks.responses, 1);
    CK_EXPECT_EQ(f.hooks.receipts, 1);
    CK_EXPECT_EQ(f.hooks.finished, 1);
    CK_EXPECT_EQ(f.output[f.output.size()-2].kind, OutputDirectiveKind::FinalResponse);
    CK_EXPECT_EQ(f.output.back().kind, OutputDirectiveKind::TaskFinished);
}

CK_TEST(LoopCore, DirectToolReceiptChecksVersionWhenBoundAtSubmission) {
    for (bool bound : {false, true}) {
        Fixture f(bound);
        int decisions = 0;
        std::string policy_receipt_version;
        f.policy.fn = [&](const Input& in) {
            if (++decisions == 1) return choose(in, ToolCallProposal{"read", {}, {}});
            if (in.last_tool_result && in.last_tool_result->receipt)
                policy_receipt_version = in.last_tool_result->receipt->tool_version;
            return choose(in, CompleteProposal{"done", {}});
        };
        f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
            const auto& call = *r.tool_call;
            CK_EXPECT_EQ(call.tool_version, bound ? "v1" : "");
            auto result = sync(r);
            tool::ToolExecutionResult executed;
            executed.status = tool::ToolInvocationStatus::Executed;
            executed.receipt = tool::OperationReceipt{r.operation.operation_id, call.call_id, call.tool_id, "v2",
                result.observation->status, result.observation->output, {}, {}, {}, true};
            result.tool_result = std::move(executed);
            return result;
        };
        f.start();
        f.executor.run_all();
        const auto task = f.snapshot();
        if (bound) {
            CK_EXPECT_EQ(task.state, TaskState::Failed);
            CK_ASSERT_TRUE(task.terminal_error);
            CK_EXPECT_EQ(task.terminal_error->code, ErrorCode::InvalidArgument);
            CK_EXPECT_EQ(f.hooks.receipts, 0);
            CK_EXPECT_EQ(decisions, 1);
        } else {
            CK_EXPECT_EQ(task.state, TaskState::Completed);
            CK_EXPECT_EQ(f.hooks.receipts, 1);
            CK_EXPECT_EQ(f.hooks.last_receipt_version, "v2");
            CK_EXPECT_EQ(policy_receipt_version, "v2");
        }
    }
}

CK_TEST(LoopCore, HookAndDispatcherConfirmationBindIdentityAndRecheckLiveGuards) {
    enum class Ending { Approve, Decline, Expired, ChangedArguments, ChangedTools, DeniedAtResume };
    for (bool pipeline_prompt : {false, true}) {
        for (auto ending : {Ending::Approve, Ending::Decline, Ending::Expired, Ending::ChangedArguments,
                            Ending::ChangedTools, Ending::DeniedAtResume}) {
            Fixture f;
            f.hooks.require_confirmation = !pipeline_prompt;
            int decisions = 0, submissions = 0, attempts = 0;
            OperationId pending_id;
            f.policy.fn = [&](const Input& input) {
                if (++decisions == 1) return choose(input, ToolCallProposal{"read", "args", input.tools.version()});
                return choose(input, CompleteProposal{"end", {}});
            };
            f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
                ++attempts;
                if (pipeline_prompt && !r.confirmation) {
                    pending_id = r.operation.operation_id;
                    DispatchOutcome result;
                    result.status = DispatchStatus::ConfirmationRequired;
                    result.confirmation_prompt = tool::ConfirmationPromptInfo{"host-check", "Approve bound action?",
                        "host-fingerprint", r.operation.goal_revision, *r.operation.tool_snapshot_version};
                    return result;
                }
                CK_EXPECT_TRUE(r.confirmation);
                CK_EXPECT_EQ(r.confirmation->approved_by, "authenticated-host");
                if (!pipeline_prompt) {
                    CK_EXPECT_EQ(confirmation_fingerprint(*r.tool_call), r.confirmation->arguments_fingerprint);
                    auto rebound = *r.tool_call;
                    rebound.host_bound_arguments["device"] = "another device";
                    CK_EXPECT_NE(confirmation_fingerprint(rebound), r.confirmation->arguments_fingerprint);
                }
                CK_EXPECT_EQ(r.operation.operation_id, pending_id);
                CK_EXPECT_EQ(r.task.task().in_flight.size(), 1u);
                ++submissions;
                return sync(r);
            };
            f.start();
            f.executor.run_all();
            CK_ASSERT_EQ(f.output.back().kind, OutputDirectiveKind::ConfirmationPrompt);
            pending_id = *f.output.back().operation_id;
            auto record = f.record(ending != Ending::Decline);
            auto prompt = EventId{*f.prompt_fields().at("prompt_id").get_if<std::string>()};
            CK_EXPECT_FALSE(f.loop.submit_confirmation(f.id, EventId{"wrong"}, pending_id, record));
            CK_EXPECT_FALSE(f.loop.submit_confirmation(f.id, prompt, OperationId{"other"}, record));
            auto wrong_revision = record;
            wrong_revision.goal_revision = GoalRevision{0};
            CK_EXPECT_FALSE(f.loop.submit_confirmation(f.id, prompt, pending_id, wrong_revision));
            auto forged = event(f.id, EventKind::UserConfirmation);
            forged.operation_id = pending_id;
            forged.payload = Value::Object{{"prompt_id", prompt.value}, {"approved", true}, {"goal_revision", "1"},
                                           {"approved_by", "untrusted"}};
            CK_ASSERT_TRUE(f.scheduler.post_event(forged));
            f.executor.run_all();
            CK_EXPECT_EQ(f.snapshot().state, TaskState::Waiting);
            CK_EXPECT_EQ(submissions, 0);
            if (ending == Ending::Expired) record.expires_at = f.clock;
            if (ending == Ending::ChangedArguments) f.hooks.rewrite = true;
            if (ending == Ending::ChangedTools) ++f.tools.version;
            if (ending == Ending::DeniedAtResume) f.hooks.deny = true;
            CK_ASSERT_TRUE(f.reply(record));
            f.executor.run_all();
            CK_EXPECT_EQ(submissions, ending == Ending::Approve ? 1 : 0);
            CK_EXPECT_EQ(attempts, static_cast<int>(pipeline_prompt) + submissions);
            CK_EXPECT_EQ(f.snapshot().state, TaskState::Completed);
            CK_EXPECT_TRUE(f.snapshot().in_flight.empty());
            CK_EXPECT_EQ(f.hooks.finished, 1);
            CK_EXPECT_FALSE(f.loop.submit_confirmation(f.id, prompt, pending_id, record));
        }
    }
}

CK_TEST(LoopCore, NeedsMoreWorkUsesMailboxAndLimitsAreCheckedBeforePolicy) {
    for (bool bounded : {false, true}) {
        Fixture f;
        int checks = 0, decisions = 0;
        f.checks.fn = [&](const TaskSnapshot&) {
            if (++checks == 1) return decision::CompletionCheckResult{decision::CompletionStatus::NeedsMoreWork,
                "missing sample", {"sample"}, {}};
            return decision::CompletionCheckResult{decision::CompletionStatus::Satisfied, {}, {}, {}};
        };
        f.policy.fn = [&](const Input& in) {
            if (++decisions == 2) CK_EXPECT_EQ(in.task.task().facts.at("loop.missing_evidence"), Value{Value::Array{"sample"}});
            return choose(in, CompleteProposal{"ok", {}});
        };
        auto p = params("task");
        if (bounded) p.budget.steps = 1;
        f.start(p);
        CK_ASSERT_TRUE(f.executor.run_one());
        CK_EXPECT_EQ(decisions, 1);
        CK_EXPECT_EQ(f.snapshot().state, TaskState::Waiting);
        f.executor.run_all();
        CK_EXPECT_EQ(decisions, bounded ? 1 : 2);
        CK_EXPECT_EQ(f.snapshot().state, bounded ? TaskState::Failed : TaskState::Completed);
        if (bounded) CK_EXPECT_EQ(f.snapshot().terminal_error->code, ErrorCode::BudgetExhausted);
        CK_EXPECT_EQ(f.hooks.finished, 1);
    }
}

CK_TEST(LoopCore, StaleVersionPolicyGuardAndDispatchRejectionsStopAtLimit) {
    for (int mode = 0; mode < 6; ++mode) {
        Fixture f;
        f.hooks.deny = mode == 3;
        int calls = 0, dispatches = 0;
        f.policy.fn = [&](const Input& in) {
            ++calls;
            if (mode == 0) return Choice::failure({ErrorCode::BackendError, "invalid plan"});
            auto result = choose(in, ToolCallProposal{"read", {}, in.tools.version()});
            if (mode == 1) result.value().based_on_goal_revision = GoalRevision{0};
            if (mode == 2) std::get<ToolCallProposal>(result.value().proposal).tool_snapshot_version = ToolSnapshotVersion{4};
            return result;
        };
        f.dispatcher.fn = [&](const DispatchRequest&, IEventSink&) {
            ++dispatches;
            DispatchOutcome rejected;
            rejected.recoverable = mode == 4;
            rejected.rejection_error = Error{ErrorCode::PermissionDenied, "not submitted"};
            return rejected;
        };
        auto p = params("task");
        p.control_policy.max_repeated_identical_actions = 0;
        p.control_policy.max_consecutive_rejections = 2;
        f.start(p);
        f.executor.run_all();
        const auto snap = f.snapshot();
        CK_EXPECT_EQ(snap.state, TaskState::Failed);
        CK_EXPECT_EQ(snap.terminal_error->code, mode == 5 ? ErrorCode::PermissionDenied : ErrorCode::BudgetExhausted);
        CK_EXPECT_EQ(calls, mode == 5 ? 1 : 2);
        CK_EXPECT_EQ(dispatches, mode < 4 ? 0 : calls);
        CK_EXPECT_TRUE(snap.in_flight.empty());
        CK_EXPECT_EQ(f.hooks.finished, 1);
    }
}

CK_TEST(LoopCore, WaitAndAskUseScopedTimersAndRepeatedWaitStops) {
    Fixture f;
    int steps = 0;
    f.policy.fn = [&](const Input& in) {
        ++steps;
        if (steps == 1) return choose(in, AskUserProposal{"which?", Deadline::at(f.clock + 20ms)});
        return choose(in, WaitProposal{"ready", Deadline::at(f.clock + 10ms)});
    };
    f.start();
    f.executor.run_all();
    CK_EXPECT_EQ(f.output.back().kind, OutputDirectiveKind::UserQuestion);
    f.scheduler.poll_timers(f.clock + 19ms);
    CK_EXPECT_EQ(f.executor.pending_count(), 0u);
    f.clock += 20ms;
    f.scheduler.poll_timers(f.clock);
    f.executor.run_all();
    CK_EXPECT_EQ(steps, 2);
    auto signal = event(f.id);
    signal.payload = "other";
    CK_EXPECT_TRUE(f.scheduler.post_event(signal));
    f.executor.run_all();
    CK_EXPECT_EQ(steps, 2);
    signal.payload = "ready";
    CK_EXPECT_TRUE(f.scheduler.post_event(signal));
    f.executor.run_all();
    CK_EXPECT_EQ(steps, 3);
    f.clock += 10ms;
    f.scheduler.poll_timers(f.clock);
    f.executor.run_all();
    CK_EXPECT_EQ(steps, 4);
    CK_EXPECT_EQ(f.snapshot().terminal_error->code, ErrorCode::BudgetExhausted);
}

CK_TEST(LoopCore, BatchCorrelatesReverseDeliveryAndCancellationIsExactlyOnce) {
    for (bool cancel : {false, true}) {
        Fixture f;
        int decisions = 0;
        std::vector<Operation> ops;
        f.policy.fn = [&](const Input& in) {
            if (++decisions == 1) {
                return choose(in, BatchProposal{{ToolCallProposal{"read", {}, in.tools.version(), "A", {}},
                    WorkflowProposal{"inspect", {}}, ToolCallProposal{"read", {}, in.tools.version(), "B", {}}}});
            }
            CK_EXPECT_EQ(in.task.task().facts.at("loop.batch_results").get_if<Value::Array>()->size(), 3u);
            return choose(in, CompleteProposal{"done", {}});
        };
        f.dispatcher.fn = [&](const DispatchRequest& request, IEventSink&) {
            ops.push_back(request.operation);
            DispatchOutcome r;
            r.status = DispatchStatus::Accepted;
            return r;
        };
        f.start();
        f.executor.run_all();
        CK_ASSERT_EQ(ops.size(), 3u);
        CK_EXPECT_NE(ops[0].operation_id, ops[2].operation_id);
        CK_EXPECT_TRUE(f.scheduler.post_event(event_for_receipt(receipt(ops[2]))));
        f.executor.run_all();
        CK_EXPECT_EQ(decisions, 1);
        if (cancel) {
            CK_ASSERT_TRUE(f.scheduler.cancel_task(f.id, CancelReason::SystemShutdown).ok());
            f.executor.run_all();
            CK_EXPECT_EQ(f.dispatcher.cancelled.size(), 2u);
            CK_EXPECT_EQ(f.hooks.finished, 1);
            CK_EXPECT_EQ(f.output.back().kind, OutputDirectiveKind::TaskFinished);
        }
        for (int i : {1, 0, 0}) CK_EXPECT_TRUE(f.scheduler.post_event(event_for_receipt(receipt(ops[i]))));
        f.executor.run_all();
        CK_EXPECT_EQ(decisions, cancel ? 1 : 2);
        CK_EXPECT_EQ(f.hooks.receipts, cancel ? 1 : 2);
        CK_EXPECT_EQ(f.hooks.finished, 1);
        CK_EXPECT_EQ(f.snapshot().state, cancel ? TaskState::Cancelled : TaskState::Completed);
        CK_EXPECT_TRUE(f.snapshot().last_observation->is_late);
        CK_EXPECT_TRUE(f.snapshot().in_flight.empty());
    }
}

CK_TEST(LoopCore, RejectedModelOutputAndExplicitFailureNeverBecomeToolActions) {
    Fixture f;
    f.hooks.reject_model = true;
    int steps = 0;
    f.policy.fn = [&](const Input& in) {
        if (++steps == 1) return choose(in, InferProposal{"inspect", {}, {}});
        CK_EXPECT_FALSE(in.model_response);
        CK_EXPECT_FALSE(in.last_observation);
        return choose(in, FailProposal{{ErrorCode::BackendError, "model rejected"}});
    };
    f.dispatcher.fn = [](const DispatchRequest& r, IEventSink&) { return sync(r); };
    f.start();
    f.executor.run_all();
    CK_EXPECT_EQ(f.snapshot().terminal_error->code, ErrorCode::BackendError);
    CK_EXPECT_EQ(f.hooks.actions, 0);
}

CK_TEST(LoopCore, SharedDriverServesConcurrentTasksOnIndependentStrands) {
    ThreadPoolExecutor executor(4);
    TaskScheduler scheduler(executor, manual_time());
    Policy policy;
    Dispatcher dispatcher;
    std::atomic<int> first{0}, finished{0}, errors{0};
    Latch overlap, done;
    policy.fn = [&](const Input& in) {
        if (in.last_observation) {
            if (in.last_observation->task_id != in.task.task().task_id) ++errors;
            return choose(in, CompleteProposal{"ok", {}});
        }
        if (++first == 2) overlap.signal();
        if (!overlap.wait()) ++errors;
        return choose(in, DelegateProposal{});
    };
    dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
        if (r.operation.kind != OperationKind::Delegate) ++errors;
        return sync(r);
    };
    LoopCore loop{{policy, dispatcher, scheduler, nullptr, nullptr, {},
        [&](const OutputDirective& out) {
            if (out.kind == OutputDirectiveKind::TaskFinished && ++finished == 32) done.signal();
        }, {}}};
    for (int i = 0; i < 32; ++i) {
        auto p = params(std::to_string(i));
        CK_ASSERT_TRUE(scheduler.register_task(p, loop).ok());
        CK_ASSERT_TRUE(scheduler.post_event(event(p.task_id, EventKind::TaskSubmitted)));
    }
    CK_EXPECT_TRUE(done.wait());
    scheduler.shutdown();
    CK_EXPECT_EQ(errors.load(), 0);
    CK_EXPECT_EQ(finished.load(), 32);
}

CK_TEST(LoopCore, CancellationInsidePolicyRetainsInitiatingReasonAndDoesNotDispatch) {
    Fixture f;
    int dispatches = 0;
    f.policy.fn = [&](const Input& in) {
        CK_EXPECT_TRUE(f.scheduler.cancel_task(f.id, CancelReason::SystemShutdown).ok());
        return choose(in, WorkflowProposal{"work", {}});
    };
    f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) { ++dispatches; return sync(r); };
    f.start();
    f.executor.run_all();
    const auto terminal = f.snapshot();
    CK_EXPECT_EQ(terminal.state, TaskState::Cancelled);
    CK_EXPECT_EQ(terminal.cancel_reason, CancelReason::SystemShutdown);
    CK_EXPECT_EQ(dispatches, 0);
    CK_EXPECT_EQ(f.hooks.finished, 1);
}

CK_TEST(LoopCore, SuspendedReceiptsAndReconciliationKeepDeliveryOrder) {
    Fixture f;
    std::vector<Operation> ops;
    int steps = 0;
    f.policy.fn = [&](const Input& in) {
        if (++steps == 1) return choose(in, BatchProposal{{ToolCallProposal{"read", "A", in.tools.version()},
                                                           ToolCallProposal{"read", "B", in.tools.version()}}});
        const auto* rows = in.task.task().facts.at("loop.batch_results").get_if<Value::Array>();
        CK_EXPECT_EQ(rows->size(), 3u);
        CK_EXPECT_EQ(rows->front().get_if<Value::Object>()->at("operation_id"), Value{ops[1].operation_id.value});
        CK_EXPECT_EQ(in.last_observation->operation_id, ops[1].operation_id);
        CK_EXPECT_EQ(in.last_tool_result->receipt->status, OperationStatus::Failed);
        CK_EXPECT_TRUE(in.last_tool_result->receipt->evidence_artifacts.empty());
        return choose(in, CompleteProposal{"reviewed", {}});
    };
    f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
        ops.push_back(r.operation);
        DispatchOutcome outcome;
        outcome.status = DispatchStatus::Accepted;
        return outcome;
    };
    f.start();
    f.executor.run_all();
    CK_EXPECT_TRUE(f.scheduler.post_event(event(f.id, EventKind::SuspendRequested)));
    CK_EXPECT_TRUE(f.scheduler.post_event(event_for_receipt(receipt(ops[1], OperationStatus::Unknown))));
    CK_EXPECT_TRUE(f.scheduler.post_event(event_for_receipt(receipt(ops[0]))));
    CK_EXPECT_TRUE(f.scheduler.post_event(event_for_receipt(receipt(ops[1], OperationStatus::Failed))));
    f.executor.run_all();
    CK_EXPECT_EQ(f.snapshot().state, TaskState::Suspended);
    CK_EXPECT_EQ(f.hooks.receipts, 0);
    CK_EXPECT_TRUE(f.scheduler.post_event(event(f.id, EventKind::ResumeRequested)));
    f.executor.run_all();
    CK_EXPECT_EQ(f.hooks.receipts, 3);
    CK_EXPECT_EQ(f.snapshot().state, TaskState::Completed);
}

CK_TEST(LoopCore, SupersededConfirmationCannotDispatchOrStrandNewGoal) {
    Fixture f;
    int steps = 0, attempts = 0;
    f.policy.fn = [&](const Input& in) {
        if (++steps == 1) return choose(in, ToolCallProposal{"read", {}, in.tools.version()});
        CK_EXPECT_EQ(in.task.task().goal_revision, GoalRevision{2});
        return choose(in, CompleteProposal{"new goal", {}});
    };
    f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
        ++attempts;
        DispatchOutcome out;
        out.status = DispatchStatus::ConfirmationRequired;
        out.confirmation_prompt = tool::ConfirmationPromptInfo{"pipeline", "approve?", "bound",
            r.operation.goal_revision, *r.operation.tool_snapshot_version};
        return out;
    };
    f.start();
    f.executor.run_all();
    CK_ASSERT_TRUE(f.reply(f.record(true)));
    CK_ASSERT_TRUE(f.scheduler.update_goal(f.id, TaskGoal{"revised", {}, {}}, GoalRevision{1}).ok());
    f.executor.run_all();
    CK_EXPECT_EQ(attempts, 1);
    CK_EXPECT_EQ(steps, 2);
    CK_EXPECT_TRUE(f.snapshot().in_flight.empty());
    CK_EXPECT_EQ(f.snapshot().state, TaskState::Completed);
}

CK_TEST(LoopCore, InferenceReservationsAndReportedTokensRespectBudget) {
    for (bool token_limit : {false, true}) {
        Fixture f;
        int decisions = 0, dispatches = 0;
        f.policy.fn = [&](const Input& in) {
            ++decisions;
            if (token_limit) return choose(in, InferProposal{"purpose", {}, {}});
            return choose(in, BatchProposal{{InferProposal{}, InferProposal{}}});
        };
        f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
            ++dispatches;
            if (token_limit) {
                CK_EXPECT_EQ(r.model_request->max_input_tokens, 2u);
                auto out = sync(r);
                out.model_response = model::ModelResponse::for_request(*r.model_request);
                out.model_response->metrics.generated_tokens = 3;
                return out;
            }
            DispatchOutcome out;
            out.status = DispatchStatus::Accepted;
            return out;
        };
        auto p = params("task");
        p.budget.inferences = 1;
        if (token_limit) p.budget.total_tokens = 2;
        f.start(p);
        f.executor.run_all();
        CK_EXPECT_EQ(dispatches, 1);
        CK_EXPECT_EQ(decisions, 1);
        CK_EXPECT_EQ(f.snapshot().terminal_error->code, ErrorCode::BudgetExhausted);
        CK_EXPECT_EQ(f.dispatcher.cancelled.size(), token_limit ? 0u : 1u);
        CK_EXPECT_EQ(f.snapshot().usage.inferences, 1u);
    }
}

CK_TEST(LoopCore, CompletionHookVetoPreservesEvidenceAndSuppressesFinalResponse) {
    Fixture f;
    f.hooks.completion_verdict = decision::CompletionCheckResult{decision::CompletionStatus::Failed,
        "missing inspection", {"inspection report"}, Error{ErrorCode::GuardRejected, "missing inspection"}};
    f.policy.fn = [](const Input& in) { return choose(in, CompleteProposal{"premature", {}}); };
    f.start();
    f.executor.run_all();
    auto task = f.snapshot();
    CK_EXPECT_EQ(task.state, TaskState::Failed);
    CK_EXPECT_EQ(task.terminal_error->message, "missing inspection");
    CK_EXPECT_EQ(task.facts.at("loop.missing_evidence"), Value{Value::Array{"inspection report"}});
    CK_EXPECT_EQ(f.hooks.finished, 1);
    for (const auto& d : f.output) CK_EXPECT_NE(d.kind, OutputDirectiveKind::FinalResponse);
}

CK_TEST(LoopCore, CancellingAtDispatcherPromptClosesUnsubmittedOperation) {
    Fixture f;
    f.policy.fn = [](const Input& in) { return choose(in, ToolCallProposal{"read", {}, in.tools.version()}); };
    f.dispatcher.fn = [](const DispatchRequest& r, IEventSink&) {
        DispatchOutcome out;
        out.status = DispatchStatus::ConfirmationRequired;
        out.confirmation_prompt = tool::ConfirmationPromptInfo{"guard", "Approve?", "site-binding",
            r.operation.goal_revision, *r.operation.tool_snapshot_version};
        return out;
    };
    f.start();
    f.executor.run_all();
    CK_EXPECT_EQ(f.snapshot().in_flight.size(), 1u);
    CK_ASSERT_TRUE(f.scheduler.cancel_task(f.id).ok());
    f.executor.run_all();
    auto task = f.snapshot();
    CK_EXPECT_EQ(task.state, TaskState::Cancelled);
    CK_EXPECT_TRUE(task.in_flight.empty());
    CK_ASSERT_TRUE(task.last_observation);
    CK_EXPECT_EQ(task.last_observation->status, OperationStatus::Cancelled);
    CK_EXPECT_TRUE(f.dispatcher.cancelled.empty());
    CK_EXPECT_EQ(f.hooks.finished, 1);
}

CK_TEST(LoopCore, DelegateJoinDeliversSchedulerEvidenceToParent) {
    Fixture f;
    const TaskId child{"child"};
    f.policy.fn = [&](const Input& in) {
        if (in.task.task().task_id == child) return choose(in, CompleteProposal{"child result", {}});
        if (!in.last_observation) {
            DelegateProposal delegate;
            delegate.goals.push_back({"inspect", {}, {}});
            return choose(in, std::move(delegate));
        }
        CK_EXPECT_EQ(in.last_observation->status, OperationStatus::Succeeded);
        CK_EXPECT_EQ(in.task.task().facts.at("loop.event").get_if<Value::Object>()->at("payload"),
                     in.last_observation->output);
        return choose(in, CompleteProposal{"joined", {}});
    };
    f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink& sink) {
        auto p = params(child.value);
        p.parent_task_id = f.id;
        CK_EXPECT_TRUE(f.scheduler.register_task(std::move(p), f.loop).ok());
        CK_EXPECT_TRUE(f.scheduler.register_subtask_group(f.id, r.operation.operation_id, JoinPolicy::All, {child}).ok());
        CK_EXPECT_TRUE(sink.post_event(event(child, EventKind::TaskSubmitted)));
        DispatchOutcome out;
        out.status = DispatchStatus::Accepted;
        return out;
    };
    f.start();
    f.executor.run_all();
    CK_EXPECT_EQ(f.snapshot().state, TaskState::Completed);
    CK_EXPECT_EQ(f.snapshot().usage.subtasks, 1u);
    CK_EXPECT_EQ(f.hooks.finished, 2);
}

CK_TEST(LoopCore, UnknownToolEffectRequiresReconciliationBeforeResubmission) {
    Fixture f;
    int decisions = 0, dispatches = 0;
    f.policy.fn = [&](const Input& in) {
        ++decisions;
        if (decisions == 3) {
            CK_EXPECT_EQ(in.last_observation->status, OperationStatus::Unknown);
            const auto* error = in.task.task().facts.at("loop.rejection").get_if<Value::Object>();
            CK_EXPECT_EQ(error->at("code"), Value{static_cast<int>(ErrorCode::OutcomeUnknown)});
            return choose(in, CompleteProposal{"reported uncertain outcome", {}});
        }
        return choose(in, ToolCallProposal{"read", "target", in.tools.version()});
    };
    f.dispatcher.fn = [&](const DispatchRequest& r, IEventSink&) {
        ++dispatches;
        auto result = sync(r);
        result.observation->status = OperationStatus::Unknown;
        return result;
    };
    f.start();
    f.executor.run_all();
    CK_EXPECT_EQ(dispatches, 1);
    CK_EXPECT_EQ(f.snapshot().state, TaskState::Completed);
}
