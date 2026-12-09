#include <concrete/runtime/loop/loop_core.hpp>

#include "fingerprint.hpp"

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <utility>

namespace concrete::runtime {
using namespace concrete::core;

namespace {
Event event_for(const TaskId& id, EventKind kind) {
    Event e;
    e.task_id = id;
    e.source = EventSource::Runtime;
    e.kind = kind;
    return e;
}
Event completion_event(Observation obs) {
    auto e = event_for(obs.task_id, EventKind::OperationCompleted);
    e.operation_id = obs.operation_id;
    e.occurred_at = obs.observed_at;
    e.payload = std::move(obs);
    return e;
}
const Value* field(const Event& event, const char* key) {
    const auto* value = std::get_if<Value>(&event.payload);
    const auto* obj = value ? value->get_if<Value::Object>() : nullptr;
    if (!obj) return nullptr;
    auto it = obj->find(key);
    return it == obj->end() ? nullptr : &it->second;
}
bool reserved(const std::string& key) {
    return key.empty() || key.rfind("loop.", 0) == 0 || key.rfind("runtime.", 0) == 0 || key.rfind("system.", 0) == 0;
}

struct Action {
    Decision decision;
    Operation op;
    bool registered = false;
};
struct Flight {
    std::shared_ptr<DispatchEvidence> evidence;
    std::optional<tool::ToolCall> call;
    std::optional<OperationStatus> observed{};
};
struct Prompt {
    EventId id;
    OperationId operation;
    tool::ConfirmationPromptInfo info;
    std::optional<tool::ConfirmationRecord> answer{};
};
struct Context {
    bool initialized = false;
    bool finished = false;
    std::uint64_t sequence = 0;
    std::size_t audit_cursor = 0;
    std::set<std::string> host_facts;
    std::set<OperationId> usable_inferences;
    GoalRevision revision;
    Value::Object constraints;
    std::optional<Observation> observation;
    std::optional<model::ModelResponse> response;
    std::optional<tool::ToolExecutionResult> tool_result;
    std::deque<Action> actions;
    std::map<OperationId, Flight> flights;
    std::optional<Prompt> prompt;
    std::optional<EventId> timer;
    Deadline wait_deadline;
    std::optional<std::string> wait_signal;
    bool awaiting_input = false;
    bool yielding = false;
    std::optional<EventId> retry;
    std::optional<Value::Array> batch_results;
};
}

struct LoopCore::Impl {
    Impl(StepDriverDependencies deps, DriverStepFn step)
        : deps(std::move(deps)), next_step(std::move(step)), hooks(std::move(this->deps.hooks)) {}
    StepDriverDependencies deps;
    DriverStepFn next_step;
    HookChain hooks;
    // Only lookup and trusted reply exchange need a lock. The task strand owns Context.
    std::mutex mutex;
    std::map<TaskId, std::unique_ptr<Context>> contexts;  // Null is a finished task.
    std::map<TaskId, Prompt> issued;

    struct Turn {
        Impl& loop;
        TaskMachine& task;
        Context& ctx;
        TaskId id;
        SessionId session;
        SteadyTimePoint now;
        const CancelToken& scheduler_cancel;

        void run(const Event&);
        void decide();
        void drain_actions(std::optional<tool::ConfirmationRecord> approval = {});
        bool submit(Action&, std::optional<tool::ConfirmationRecord>);
        bool guard_tool(Action&, tool::ToolCall&, const std::optional<tool::ConfirmationRecord>&);
        void prompt(Action&, const tool::ToolCall&, tool::ConfirmationPromptInfo);
        void answer(const Event&);
        void receipts();
        std::optional<Error> observe(const TrackedOperation&, Flight&, const Observation&, bool first);
        void complete(const Decision&, const CompleteProposal&);
        void finish();
        void fail(Error);
        bool allowed();
        void reject(Error, bool recoverable = true);
        void abandon_actions(const Error&, OperationStatus status = OperationStatus::Failed);
        void wait();
        void timed_wait(Deadline);
        void emit(OutputDirectiveKind, Value, std::optional<OperationId> = {});
        std::string next_id();
        void forget_prompt();
        void patch(Value::Object facts, Value::Object constraints);
        TaskSnapshot snapshot() const;
        std::optional<tool::ToolSnapshot> tools();
        bool outstanding() const;
        bool unresolved_attempt(const Operation&) const;
    };
};

void LoopCore::Impl::Turn::emit(OutputDirectiveKind kind, Value value, std::optional<OperationId> op) {
    if (loop.deps.on_output) loop.deps.on_output({kind, id, session, std::move(op), std::move(value)});
}
std::string LoopCore::Impl::Turn::next_id() {
    if (ctx.sequence == std::numeric_limits<std::uint64_t>::max()) {
        fail({ErrorCode::BudgetExhausted, "Task operation ID space exhausted"});
        return {};
    }
    return id.value + "/loop/" + std::to_string(++ctx.sequence);
}
void LoopCore::Impl::Turn::forget_prompt() {
    ctx.prompt.reset();
    std::lock_guard<std::mutex> lock(loop.mutex);
    loop.issued.erase(id);
}
void LoopCore::Impl::Turn::finish() {
    if (ctx.finished || !is_terminal(task.state())) return;
    ctx.finished = true;
    // A dispatcher-issued prompt has a registered ID but no backend work.
    // Settle it locally so a terminal snapshot never waits for an impossible receipt.
    if (task.state() == TaskState::Cancelled)
        abandon_actions({ErrorCode::Cancelled, "Task cancelled before submission"}, OperationStatus::Cancelled);
    else
        abandon_actions({ErrorCode::IllegalStateTransition, "Task finished before submission"});
    // An accepted inference consumes a call even if cancellation wins the race
    // with its receipt. No token metrics have been reported for these calls.
    for (const auto& flight : ctx.flights) {
        if (!flight.second.observed && task.operations().find(flight.first)->operation.kind == OperationKind::Infer)
            task.record_inference(0, 0);
    }
    const auto snap = task.snapshot(now);
    for (const auto& op : snap.task().in_flight) loop.deps.dispatcher.cancel_operation(op.operation_id);
    auto error = snap.task().terminal_error;
    if (!error && snap.task().cancel_reason) {
        error = snap.task().cancel_reason == CancelReason::TimedOut
            ? Error{ErrorCode::Timeout, "Task deadline reached"} : Error{ErrorCode::Cancelled, "Task cancelled"};
    }
    loop.hooks.run_on_task_finished(snap, error);
    Value::Object status{{"state", static_cast<int>(snap.task().state)}};
    if (error) { status.emplace("error_code", static_cast<int>(error->code)); status.emplace("message", error->message); }
    if (snap.task().cancel_reason) status.emplace("cancel_reason", static_cast<int>(*snap.task().cancel_reason));
    emit(OutputDirectiveKind::TaskFinished, std::move(status));
}
void LoopCore::Impl::Turn::fail(Error error) {
    if (!is_terminal(task.state())) (void)task.fail(std::move(error), now);
    finish();
}
bool LoopCore::Impl::Turn::allowed() {
    const auto check = task.allow_advance(now);
    if (check.allowed) return true;
    if (check.stop_error->code == ErrorCode::Timeout || check.stop_error->code == ErrorCode::Cancelled) {
        auto cancel = event_for(id, EventKind::CancelRequested);
        cancel.payload = static_cast<int>(scheduler_cancel.reason().value_or(*check.cancel_reason));
        (void)task.apply_event(cancel, now);
        finish();
    } else fail(*check.stop_error);
    return false;
}
void LoopCore::Impl::Turn::wait() {
    if (task.state() == TaskState::Running) (void)task.enter_waiting(now);
}
void LoopCore::Impl::Turn::timed_wait(Deadline deadline) {
    ctx.wait_deadline = deadline;
    auto delay = deadline.remaining(now);
    wait();
    if (!delay || !loop.deps.schedule_timer) return;
    auto e = event_for(id, EventKind::TimerFired);
    e.event_id = EventId{next_id()};
    if (ctx.finished) return;
    ctx.timer = e.event_id;
    auto when = now > SteadyTimePoint::max() - *delay ? SteadyTimePoint::max() : now + *delay;
    loop.deps.schedule_timer(id, when, std::move(e));
}
void LoopCore::Impl::Turn::abandon_actions(const Error& error, OperationStatus status) {
    // A dispatcher rejection/prompt guarantees non-submission. Close only these
    // local registrations; actual submissions stay in the tracker for real receipts.
    for (const auto& action : ctx.actions) {
        if (!action.registered) continue;
        Observation obs{action.op.operation_id, id, action.op.goal_revision, action.op.step_id,
                        status, {}, error, {}, std::chrono::system_clock::now(), false};
        (void)task.apply_event(completion_event(std::move(obs)), now);
    }
    ctx.actions.clear();
    forget_prompt();
}
void LoopCore::Impl::Turn::reject(Error error, bool recoverable) {
    abandon_actions(error);
    task.set_fact("loop.rejection", Value::Object{{"code", static_cast<int>(error.code)}, {"message", error.message}});
    task.record_decision_rejection();
    if (!recoverable) { fail(std::move(error)); return; }
    task.record_retry();
    ctx.awaiting_input = false;
    ctx.wait_signal.reset();
    ctx.timer.reset();
    if (!allowed()) return;
    auto e = event_for(id, EventKind::ExternalSignal);
    e.event_id = EventId{next_id()};
    if (ctx.finished) return;
    ctx.retry = e.event_id;
    wait();
    if (!loop.deps.event_sink.post_event(std::move(e))) fail({ErrorCode::QueueFull, "Cannot enqueue a decision retry"});
}

void LoopCore::Impl::Turn::patch(Value::Object facts, Value::Object constraints) {
    for (auto& f : facts) {
        if (!reserved(f.first) && !ctx.host_facts.count(f.first)) task.set_fact(f.first, std::move(f.second));
    }
    if (!constraints.empty()) {
        for (auto& f : constraints) ctx.constraints.insert_or_assign(f.first, std::move(f.second));
        task.set_fact("loop.additional_constraints", ctx.constraints);
    }
}
TaskSnapshot LoopCore::Impl::Turn::snapshot() const {
    auto base = task.snapshot(now);
    if (ctx.constraints.empty()) return base;
    // Preserve host constraints on conflicts. Non-object constraints keep
    // their frozen representation; additional checks are also visible in facts.
    const auto& constraints = base.task().goal.constraints;
    if (constraints.type() != Value::Type::Null && constraints.type() != Value::Type::Object) return base;
    Task copy = base.task();
    auto merged = ctx.constraints;
    if (const auto* host = constraints.get_if<Value::Object>()) {
        for (const auto& f : *host) merged.insert_or_assign(f.first, f.second);
    }
    copy.goal.constraints = std::move(merged);
    return TaskSnapshot{copy};
}
std::optional<tool::ToolSnapshot> LoopCore::Impl::Turn::tools() {
    if (!loop.deps.tool_snapshots) return {};
    auto result = loop.deps.tool_snapshots->snapshot(snapshot());
    task.set_active_tool_snapshot(result.version());
    return result;
}
bool LoopCore::Impl::Turn::outstanding() const {
    for (const auto& entry : ctx.flights) {
        const auto* tracked = task.operations().find(entry.first);
        if (tracked && tracked->operation.goal_revision == ctx.revision && !tracked->has_terminal_receipt()) return true;
    }
    return false;
}

bool LoopCore::Impl::Turn::unresolved_attempt(const Operation& op) const {
    if (op.kind != OperationKind::ExecuteTool && op.kind != OperationKind::ExecuteWorkflow) return false;
    for (const auto& flight : ctx.flights) {
        if (!flight.second.observed) continue;
        const auto& prior = *task.operations().find(flight.first);
        if (prior.operation.goal_revision != op.goal_revision || prior.operation.kind != op.kind ||
            prior.operation.capability_id != op.capability_id || prior.operation.arguments != op.arguments) continue;
        const auto& receipt = *prior.terminal_observation;
        if (!can_auto_retry(prior.operation.side_effect, receipt.status) || !receipt.error || !receipt.error->retryable)
            return true;
    }
    return false;
}

void LoopCore::Impl::Turn::prompt(Action& action, const tool::ToolCall& call, tool::ConfirmationPromptInfo info) {
    if (info.prompt.empty() || info.arguments_fingerprint.empty() || info.goal_revision != action.op.goal_revision ||
        (action.op.tool_snapshot_version && action.op.tool_snapshot_version != info.tool_snapshot_version) ||
        (!action.registered && call.tool_version.empty())) {
        reject({ErrorCode::VersionMismatch, "Confirmation prompt is missing its current action binding"});
        return;
    }
    auto prompt_id = EventId{next_id()};
    if (ctx.finished) return;
    Prompt pending{std::move(prompt_id), action.op.operation_id, std::move(info)};
    ctx.prompt = pending;
    {
        std::lock_guard<std::mutex> lock(loop.mutex);
        loop.issued.insert_or_assign(id, pending);
    }
    wait();
    const auto& binding = pending.info;
    emit(OutputDirectiveKind::ConfirmationPrompt, Value::Object{{"prompt_id", pending.id.value},
        {"goal_revision", std::to_string(binding.goal_revision.value())}, {"prompt", binding.prompt},
        {"guard_name", binding.guard_name}, {"tool_id", call.tool_id}, {"tool_version", call.tool_version},
        {"arguments_fingerprint", binding.arguments_fingerprint},
        {"tool_snapshot_version", std::to_string(binding.tool_snapshot_version.value())}}, pending.operation);
}

void LoopCore::Impl::Turn::answer(const Event& event) {
    const auto& pending = *ctx.prompt;
    const auto* prompt_id = field(event, "prompt_id");
    const auto* revision = field(event, "goal_revision");
    const auto* approved_value = field(event, "approved");
    const auto* approved = approved_value ? approved_value->get_if<bool>() : nullptr;
    const bool resuming = event.kind == EventKind::ResumeRequested;
    if (!resuming && (event.operation_id != pending.operation || !prompt_id || *prompt_id != Value{pending.id.value} ||
        !revision || *revision != Value{std::to_string(ctx.revision.value())} || !approved)) {
        wait();
        return;
    }
    std::optional<tool::ConfirmationRecord> record;
    {
        std::lock_guard<std::mutex> lock(loop.mutex);
        auto it = loop.issued.find(id);
        if (it != loop.issued.end() && it->second.id == pending.id) record = it->second.answer;
    }
    if (!record || (!resuming && record->approved != *approved)) { wait(); return; }
    if (!record->approved) { reject({ErrorCode::GuardRejected, "Confirmation declined"}); return; }
    drain_actions(std::move(record));
}

bool LoopCore::Impl::Turn::guard_tool(Action& action, tool::ToolCall& call,
                                      const std::optional<tool::ConfirmationRecord>& approval) {
    if (approval && !approval->is_valid_for(call, ctx.prompt->info.arguments_fingerprint, now)) {
        reject({ErrorCode::GuardRejected, "Approval expired or no longer matches the tool binding"});
        return false;
    }
    if (loop.hooks.empty()) return true;
    for (unsigned pass = 0; pass < 3; ++pass) {
        auto check = loop.hooks.run_before_action(snapshot(), call, approval);
        if (check.outcome.kind == tool::GuardVerdictKind::Deny) {
            reject({ErrorCode::GuardRejected, check.outcome.deciding_guard->reason});
            return false;
        }
        if (check.arguments_modified) {
            if (approval || action.registered) {
                reject({ErrorCode::GuardRejected, "Revised arguments invalidate the pending approval"});
                return false;
            }
            call.arguments = std::move(check.call.arguments);
            action.op.arguments = call.arguments;
            std::get<ToolCallProposal>(action.decision.proposal).arguments = call.arguments;
            continue;
        }
        if (check.outcome.kind == tool::GuardVerdictKind::RequireConfirmation) {
            if (approval) { reject({ErrorCode::GuardRejected, "Guard requires a different approval"}); return false; }
            const auto& guard = *check.outcome.deciding_guard;
            prompt(action, call, {guard.guard_name, guard.confirmation_prompt.value_or(guard.reason),
                confirmation_fingerprint(call), call.goal_revision, call.tool_snapshot_version});
            return false;
        }
        return true;
    }
    reject({ErrorCode::GuardRejected, "Tool arguments did not stabilize during revalidation"});
    return false;
}

bool LoopCore::Impl::Turn::submit(Action& action, std::optional<tool::ConfirmationRecord> approval) {
    auto active = tools();
    auto check = task.validate_decision(action.decision);
    if (!check.ok()) { reject(check.error()); return false; }
    auto snap = snapshot();
    std::optional<std::string> call_id;
    std::optional<OperationId> inference;
    std::optional<tool::ToolCall> call;
    std::optional<model::ModelRequest> model_request;
    bool modified = false;
    std::vector<model::OutputConstraint> required_constraints;
    auto& op = action.op;
    if (auto* proposal = std::get_if<ToolCallProposal>(&action.decision.proposal)) {
        const auto* binding = active ? active->find(proposal->tool_id) : nullptr;
        if ((active && !binding) || (!active && (proposal->model_call_id || proposal->source_inference_operation_id))) {
            reject({ErrorCode::VersionMismatch, "Tool is absent from the current frozen tool set"});
            return false;
        }
        call_id = proposal->model_call_id;
        inference = proposal->source_inference_operation_id;
        if (inference) {
            const auto* source = task.operations().find(*inference);
            if (!ctx.usable_inferences.count(*inference) || !source || source->operation.kind != OperationKind::Infer || source->status != OperationStatus::Succeeded ||
                source->operation.goal_revision != op.goal_revision || source->operation.tool_snapshot_version != op.tool_snapshot_version) {
                reject({ErrorCode::StaleDecision, "Tool call cites an obsolete inference"});
                return false;
            }
        }
        call.emplace();
        call->trace = task.operation_trace(op, now);
        call->call_id = call_id.value_or(op.operation_id.value);
        call->tool_id = proposal->tool_id;
        if (binding) {
            call->tool_version = binding->tool_version;
            op.side_effect = binding->side_effect;
        }
        call->tool_snapshot_version = op.tool_snapshot_version.value_or(ToolSnapshotVersion{});
        if (approval && !binding && action.registered) {
            // A direct host call can be bound by the dispatcher at its prompt.
            // Its pipeline must recompute the final binding on resubmission.
            call->tool_version = approval->tool_version;
            call->tool_snapshot_version = ctx.prompt->info.tool_snapshot_version;
        }
        call->task_id = id;
        call->goal_revision = op.goal_revision;
        call->operation_id = op.operation_id;
        call->step_id = op.step_id;
        call->deadline = op.deadline;
        call->arguments = proposal->arguments;
        if (!guard_tool(action, *call, approval)) return false;
    } else if (op.kind == OperationKind::Infer) {
        auto remaining = snap.remaining_budget().inferences;
        std::size_t pending = 0;
        for (const auto& f : ctx.flights) {
            const auto* tracked = task.operations().find(f.first);
            if (!f.second.observed && tracked->operation.kind == OperationKind::Infer) ++pending;
        }
        if (remaining && pending >= *remaining) { fail({ErrorCode::BudgetExhausted, "Inference budget exhausted"}); return false; }
        model_request.emplace();
        auto& request = *model_request;
        request.trace = task.operation_trace(op, now);
        request.task_id = id;
        request.session_id = snap.task().session_id;
        request.request_id = model::ModelRequestId{op.operation_id.value};
        request.operation_id = op.operation_id;
        request.goal_revision = op.goal_revision;
        request.step_id = op.step_id;
        request.deadline = op.deadline;
        request.allow_cloud_upload = snap.task().allow_cloud_upload;
        const auto& infer = std::get<InferProposal>(action.decision.proposal);
        if (!infer.purpose.empty()) {
            model::Message instruction;
            instruction.content.emplace_back(model::TextPart{infer.purpose});
            request.messages.push_back(std::move(instruction));
        }
        request.max_input_tokens = snap.remaining_budget().input_tokens;
        request.sampling.max_output_tokens = snap.remaining_budget().output_tokens;
        if (const auto total = snap.remaining_budget().total_tokens) {
            request.max_input_tokens = std::min(request.max_input_tokens.value_or(*total), *total);
            request.sampling.max_output_tokens = std::min(request.sampling.max_output_tokens.value_or(*total), *total);
        }
        if (active) request.tools = active->to_model_tool_set();
        auto patch = loop.hooks.run_before_inference(snap, request);
        modified = patch.modified();
        required_constraints = std::move(patch.required_constraints);
        for (auto& message : patch.additional_messages) request.messages.push_back(std::move(message));
        if (patch.output_constraint) request.output_constraint = std::move(*patch.output_constraint);
    }
    if (active) {
        const auto live = tools();
        if (live->version() != active->version() || (op.kind == OperationKind::Infer &&
            op.tool_snapshot_version != active->version())) {
            reject({ErrorCode::VersionMismatch, "Frozen tool set changed before submission"});
            return false;
        }
    }
    check = task.validate_decision(action.decision);
    if (!check.ok()) { reject(check.error()); return false; }
    if (!allowed()) return false;
    if (unresolved_attempt(op)) {
        reject({ErrorCode::OutcomeUnknown, "Reconcile the earlier operation before repeating this action"});
        return false;
    }
    if (!action.registered) {
        auto registered = task.prepare_operation(op, call_id, inference);
        if (!registered.ok()) {
            if (allowed()) reject(registered.error(), false);
            return false;
        }
        op = std::move(registered).value();
        action.registered = true;
    }
    if (call) call->cancel_token = op.cancel_token;
    if (model_request) model_request->cancel_token = op.cancel_token;
    auto evidence = std::make_shared<DispatchEvidence>();
    DispatchRequest request{op, action.decision.proposal, snapshot(), call_id, inference,
        approval, std::move(active), call, std::move(model_request), modified, evidence, std::move(required_constraints)};
    auto outcome = loop.deps.dispatcher.dispatch(request, loop.deps.event_sink);
    switch (outcome.status) {
    case DispatchStatus::Rejected:
        reject(outcome.rejection_error.value_or(Error{ErrorCode::GuardRejected, "Dispatch rejected"}), outcome.recoverable);
        return false;
    case DispatchStatus::ConfirmationRequired:
        if (!call || !outcome.confirmation_prompt || approval) {
            reject({ErrorCode::ConfirmationRequired, "Dispatcher did not accept the confirmation binding"});
        } else prompt(action, *call, std::move(*outcome.confirmation_prompt));
        return false;
    case DispatchStatus::Accepted:
    case DispatchStatus::CompletedSynchronously:
        break;
    }
    // Ownership passed to the backend. Never close this operation as unsubmitted.
    action.registered = false;
    ctx.flights.emplace(op.operation_id, Flight{evidence, std::move(call)});
    if (outcome.model_response || (outcome.tool_result && outcome.tool_result->status == tool::ToolInvocationStatus::Executed)) {
        auto status = outcome.observation ? outcome.observation->status : OperationStatus::Succeeded;
        if (outcome.tool_result && outcome.tool_result->receipt) status = outcome.tool_result->receipt->status;
        evidence->publish(status, {std::move(outcome.tool_result), std::move(outcome.model_response)});
    }
    if (approval) forget_prompt();
    if (outcome.status == DispatchStatus::Accepted) {
        auto e = event_for(id, EventKind::OperationAccepted);
        e.operation_id = op.operation_id;
        e.occurred_at = std::chrono::system_clock::now();
        // An async backend may already have enqueued its completion during
        // dispatch. Record acceptance on this strand before yielding to it.
        auto accepted = task.apply_event(e, now);
        if (!accepted.ok()) { fail(accepted.error()); return false; }
    } else {
        const auto& obs = outcome.observation;
        if (!obs || obs->task_id != id || obs->operation_id != op.operation_id ||
            obs->goal_revision != op.goal_revision || obs->step_id != op.step_id || !is_terminal(obs->status)) {
            fail({ErrorCode::InvalidArgument, "Synchronous dispatch requires a correlated terminal observation"});
            return false;
        }
        auto receipt = completion_event(std::move(*outcome.observation));
        if (!loop.deps.event_sink.post_event(receipt)) {
            // Closed intake cannot run another turn. Preserve actual backend
            // evidence through the terminal audit path without invoking a driver.
            (void)task.fail({ErrorCode::QueueFull, "Cannot queue synchronous receipt"}, now);
            (void)task.apply_event(receipt, now);
            finish();
            return false;
        }
    }
    return true;
}

void LoopCore::Impl::Turn::drain_actions(std::optional<tool::ConfirmationRecord> approval) {
    while (!ctx.actions.empty()) {
        if (!submit(ctx.actions.front(), std::move(approval))) return;
        approval.reset();
        ctx.actions.pop_front();
    }
    wait();
}

std::optional<Error> LoopCore::Impl::Turn::observe(const TrackedOperation& tracked, Flight& flight,
                                                   const Observation& obs, bool first) {
    const auto& op = tracked.operation;
    auto details = flight.evidence->take(obs.status);
    const bool current = obs.goal_revision == ctx.revision && !obs.is_late;
    if (current && obs.step_id != op.step_id) {
        if (first && op.kind == OperationKind::Infer) task.record_inference(0, 0);
        return Error{ErrorCode::InvalidArgument, "Receipt step does not match its registered operation"};
    }
    if (op.kind == OperationKind::Infer) {
        const auto& response = details.model_response;
        if (response && (response->task_id != id || response->operation_id != op.operation_id ||
            response->session_id != session || response->request_id.value != op.operation_id.value ||
            response->goal_revision != op.goal_revision || response->step_id != op.step_id ||
            response->tool_snapshot_version != op.tool_snapshot_version)) {
            if (first) task.record_inference(0, 0);
            if (!current) return {};
            ctx.response.reset();
            return Error{ErrorCode::StaleDecision, "Model response does not match its submitted inference"};
        }
        const auto metrics = response ? response->metrics : model::InferenceMetrics{};
        if (first) task.record_inference(metrics.prompt_tokens.value_or(0), metrics.generated_tokens.value_or(0));
        if (!current) return {};
        ctx.response.reset();
        if (obs.status == OperationStatus::Succeeded) {
            model::ModelResponse candidate;
            if (response) candidate = *response;
            else {
                candidate.task_id = id;
                candidate.session_id = session;
                candidate.request_id = model::ModelRequestId{op.operation_id.value};
                candidate.operation_id = op.operation_id;
                candidate.step_id = op.step_id;
                candidate.goal_revision = op.goal_revision;
                candidate.tool_snapshot_version = op.tool_snapshot_version;
                if (const auto* text = obs.output.get_if<std::string>()) candidate.text = *text;
            }
            auto checked = loop.hooks.empty() ? decision::AfterInferenceOutcome{}
                                              : loop.hooks.run_after_inference(snapshot(), candidate);
            if (checked.rejection) { ctx.observation.reset(); return checked.rejection; }
            if (candidate.error) return candidate.error;
            switch (candidate.finish_reason) {
            case model::FinishReason::Error:
            case model::FinishReason::TimedOut:
            case model::FinishReason::Cancelled:
            case model::FinishReason::ContentFiltered:
                return Error{ErrorCode::GuardRejected, "Model did not produce a usable response"};
            default:
                break;
            }
            if (!candidate.tool_calls.empty() && candidate.finish_reason != model::FinishReason::ToolCalls &&
                candidate.finish_reason != model::FinishReason::Stop) {
                ctx.observation.reset();
                return Error{ErrorCode::GuardRejected, "Incomplete model result cannot propose tool calls"};
            }
            if (checked.normalized_text) candidate.text = std::move(*checked.normalized_text);
            ctx.response = std::move(candidate);
            ctx.usable_inferences.insert(op.operation_id);
        }
    }
    if (!current) return {};
    ctx.observation = obs;
    if (flight.call) {
        const auto& call = *flight.call;
        tool::ToolExecutionResult result;
        if (details.tool_result) {
            result = std::move(*details.tool_result);
            const auto& receipt = result.receipt;
            if (result.status != tool::ToolInvocationStatus::Executed || !receipt ||
                receipt->operation_id != op.operation_id || receipt->call_id != call.call_id ||
                receipt->tool_id != call.tool_id ||
                (!call.tool_version.empty() && receipt->tool_version != call.tool_version) ||
                receipt->status != obs.status || receipt->raw_output != obs.output) {
                ctx.tool_result.reset();
                return Error{ErrorCode::InvalidArgument, "Tool evidence does not match the authoritative observation"};
            }
        } else {
            result.status = tool::ToolInvocationStatus::Executed;
            result.receipt = tool::OperationReceipt{op.operation_id, call.call_id, call.tool_id, call.tool_version,
                obs.status, obs.output, obs.error, obs.evidence_artifacts, obs.observed_at, false, op.side_effect};
        }
        if (result.model_view && (result.model_view->call_id != call.call_id || result.model_view->tool_id != call.tool_id)) {
            result.model_view.reset();  // A misaddressed presentation cannot replace the execution receipt.
        }
        if (!loop.hooks.empty()) {
            auto patch = loop.hooks.run_after_action(snapshot(), *result.receipt, result.model_view);
            Value::Array evidence;
            for (const auto& artifact : patch.additional_evidence) evidence.emplace_back(artifact.value);
            task.set_fact("loop.additional_evidence", std::move(evidence));
            task.set_fact("loop.model_summary_hint", patch.model_summary_hint ? Value{*patch.model_summary_hint} : Value{});
        }
        ctx.tool_result = std::move(result);
    }
    if (ctx.batch_results) {
        ctx.batch_results->emplace_back(Value::Object{{"operation_id", op.operation_id.value},
            {"status", static_cast<int>(obs.status)}, {"output", obs.output}});
        task.set_fact("loop.batch_results", *ctx.batch_results);
    }
    task.record_progress();
    return {};
}

void LoopCore::Impl::Turn::receipts() {
    // Replay only new entries, in delivery order. A suspended task can have
    // several completions (including reconciliation) before its next driver turn.
    const auto& log = task.operations().audit_log();
    const auto end = log.size();
    std::optional<Error> rejection;
    while (ctx.audit_cursor < end) {
        const auto& entry = log[ctx.audit_cursor++];
        if (!entry.observation || entry.is_duplicate) continue;
        auto it = ctx.flights.find(entry.operation_id);
        if (it == ctx.flights.end()) continue;
        auto obs = *entry.observation;
        obs.is_late = entry.is_late;
        const auto& tracked = *task.operations().find(obs.operation_id);
        auto error = observe(tracked, it->second, obs, !it->second.observed);
        if (!rejection && error) rejection = std::move(error);
        it->second.observed = obs.status;
        if (is_outcome_certain(obs.status)) ctx.flights.erase(it);
    }
    if (rejection) reject(*rejection, rejection->code != ErrorCode::InvalidArgument);
}

void LoopCore::Impl::Turn::complete(const Decision& decision, const CompleteProposal& proposal) {
    const auto snap = snapshot();
    std::optional<decision::CompletionCheckResult> check;
    if (loop.deps.completion_validator) check = loop.deps.completion_validator->validate(snap, proposal);
    if (auto hooks = loop.hooks.run_before_task_complete(snap, proposal)) {
        HookChain::merge_completion(check, std::move(*hooks));
    }
    auto valid = task.validate_decision(decision);
    if (!valid.ok()) { reject(valid.error()); return; }
    if (!allowed()) return;
    if (check && check->status != decision::CompletionStatus::Satisfied) {
        Value::Array missing;
        for (const auto& item : check->missing_evidence) missing.emplace_back(item);
        task.set_fact("loop.missing_evidence", std::move(missing));
        auto error = check->error.value_or(Error{ErrorCode::GuardRejected, check->reason});
        reject(std::move(error), check->status == decision::CompletionStatus::NeedsMoreWork);
        return;
    }
    auto result = task.complete(now);
    if (!result.ok()) { fail(result.error()); return; }
    emit(OutputDirectiveKind::FinalResponse, proposal.output);
    finish();
}

void LoopCore::Impl::Turn::decide() {
    if (!allowed()) return;
    ctx.retry.reset();
    ctx.timer.reset();
    ctx.wait_signal.reset();
    ctx.awaiting_input = false;
    if (!loop.hooks.empty()) {
        auto result = loop.hooks.run_before_decision(snapshot());
        patch(std::move(result.additional_facts), std::move(result.additional_constraints));
        if (result.domain_hint) task.set_fact("loop.domain_hint", *result.domain_hint);
    }
    task.record_step();
    if (!allowed()) return;
    auto active = tools();
    const auto decision_snapshot = snapshot();
    if (decision_snapshot.task().goal_revision != ctx.revision) {
        reject({ErrorCode::StaleDecision, "Goal changed while preparing the decision"});
        return;
    }
    if (ctx.response && ctx.response->tool_snapshot_version &&
        (!active || ctx.response->tool_snapshot_version != active->version())) ctx.response.reset();
    decision::DecisionInput input{decision_snapshot, ctx.response, ctx.observation, ctx.tool_result,
                                  active.value_or(tool::ToolSnapshot{})};
    auto proposed = loop.next_step(task, input, now);
    if (!proposed.ok()) { reject(proposed.error()); return; }
    if (const auto* local = std::get_if<YieldStep>(&proposed.value())) {
        task.record_action_fingerprint(local->fingerprint);
        if (!allowed()) return;
        auto e = event_for(id, EventKind::ExternalSignal);
        e.event_id = EventId{next_id()};
        if (ctx.finished) return;
        ctx.retry = e.event_id;
        ctx.yielding = true;
        wait();
        if (!loop.deps.event_sink.post_event(std::move(e))) fail({ErrorCode::QueueFull, "Cannot enqueue local step"});
        return;
    }
    auto decision = std::get<Decision>(std::move(proposed).value());
    auto valid = task.validate_decision(decision);
    if (!valid.ok()) { reject(valid.error()); return; }
    task.record_action_fingerprint(detail::action_fingerprint(decision));
    if (!allowed()) return;
    if (auto* p = std::get_if<CompleteProposal>(&decision.proposal)) { complete(decision, *p); return; }
    if (auto* p = std::get_if<FailProposal>(&decision.proposal)) { fail(p->error); return; }
    if (auto* p = std::get_if<WaitProposal>(&decision.proposal)) {
        ctx.wait_signal = p->signal;
        task.set_fact("loop.wait_signal", p->signal);
        timed_wait(p->deadline);
        return;
    }
    if (auto* p = std::get_if<AskUserProposal>(&decision.proposal)) {
        ctx.awaiting_input = true;
        timed_wait(p->deadline);
        emit(OutputDirectiveKind::UserQuestion, p->question);
        return;
    }

    auto enqueue = [&](Decision::Proposal proposal) {
        Operation op;
        op.operation_id = OperationId{next_id()};
        if (ctx.finished) return;
        op.task_id = id;
        op.step_id = decision.step_id;
        op.goal_revision = decision.based_on_goal_revision;
        op.deadline = input.task.task().deadline;
        if (auto* tool = std::get_if<ToolCallProposal>(&proposal)) {
            op.kind = OperationKind::ExecuteTool;
            op.capability_id = tool->tool_id;
            op.arguments = tool->arguments;
            if (active) tool->tool_snapshot_version = active->version();
            op.tool_snapshot_version = tool->tool_snapshot_version;
        } else if (auto* workflow = std::get_if<WorkflowProposal>(&proposal)) {
            op.kind = OperationKind::ExecuteWorkflow;
            op.capability_id = workflow->workflow_id;
            op.arguments = workflow->arguments;
        } else if (std::holds_alternative<DelegateProposal>(proposal)) {
            op.kind = OperationKind::Delegate;
        } else {
            op.kind = OperationKind::Infer;
            if (active) op.tool_snapshot_version = active->version();
        }
        ctx.actions.push_back({Decision{decision.step_id, decision.based_on_goal_revision,
            decision.based_on_plan_revision, decision.rationale, std::move(proposal)}, std::move(op)});
    };
    ctx.batch_results.reset();
    if (auto* batch = std::get_if<BatchProposal>(&decision.proposal)) {
        if (batch->calls.empty()) { reject({ErrorCode::InvalidArgument, "Empty operation batch"}); return; }
        ctx.batch_results.emplace();
        task.set_fact("loop.batch_results", Value::Array{});
        for (const auto& item : batch->calls) {
            std::visit([&](const auto& proposal) { enqueue(proposal); }, item);
            if (ctx.finished) return;
        }
    } else enqueue(std::move(decision.proposal));
    if (!ctx.finished) drain_actions();
}

void LoopCore::Impl::Turn::run(const Event& event) {
    if (is_terminal(task.state())) { finish(); return; }
    if (ctx.finished || task.state() != TaskState::Running) return;
    auto snap = snapshot();
    if (!ctx.initialized) {
        ctx.initialized = true;
        ctx.revision = snap.task().goal_revision;
        for (const auto& fact : snap.task().facts) ctx.host_facts.insert(fact.first);
        auto created = loop.hooks.run_on_task_created(snap);
        patch(std::move(created.additional_facts), std::move(created.additional_constraints));
        emit(OutputDirectiveKind::StatusUpdate, "Running");
    }
    const bool goal_changed = ctx.revision != snap.task().goal_revision;
    if (goal_changed) {
        abandon_actions({ErrorCode::StaleDecision, "Goal superseded the unsubmitted action"});
        ctx.revision = snap.task().goal_revision;
        ctx.usable_inferences.clear();
        ctx.response.reset();
        ctx.tool_result.reset();
        ctx.observation.reset();
        ctx.timer.reset();
        ctx.retry.reset();
        ctx.yielding = false;
        ctx.batch_results.reset();
    }
    if (!allowed()) return;
    receipts();
    if (task.state() != TaskState::Running) return;
    if (!allowed()) return;
    if (goal_changed) { decide(); return; }
    if (ctx.yielding) {
        const bool continuation = event.kind == EventKind::ExternalSignal && event.source == EventSource::Runtime &&
                                  ctx.retry == event.event_id;
        if (!continuation && event.kind != EventKind::ResumeRequested) { wait(); return; }
        ctx.yielding = false;
    }
    if (ctx.prompt) {
        if (event.kind == EventKind::UserConfirmation || event.kind == EventKind::ResumeRequested) answer(event);
        else wait();
        return;
    }
    if (event.kind == EventKind::UserConfirmation) { wait(); return; }
    if (event.kind == EventKind::TimerFired && event.event_id.value.rfind(id.value + "/loop/", 0) == 0 &&
        event.event_id != ctx.timer) { wait(); return; }
    if (event.kind == EventKind::ExternalSignal && event.source == EventSource::Runtime &&
        event.event_id.value.rfind(id.value + "/loop/", 0) == 0 && event.event_id != ctx.retry) { wait(); return; }
    // A receipt can reconcile a prior step while this step awaits interaction.
    // Audit it above and keep the current wait until its own condition is met.
    const bool timeout = (event.kind == EventKind::TimerFired && ctx.timer == event.event_id) ||
        (event.kind == EventKind::ResumeRequested && ctx.wait_deadline.is_expired(now));
    if (ctx.awaiting_input && event.kind != EventKind::UserInput && !timeout) { wait(); return; }
    if (ctx.wait_signal && event.kind != EventKind::ExternalSignal && !timeout) { wait(); return; }
    if (ctx.wait_signal && !ctx.wait_signal->empty() && event.kind == EventKind::ExternalSignal) {
        const auto* payload = std::get_if<Value>(&event.payload);
        const auto* signal = field(event, "signal");
        if (event.event_id.value != *ctx.wait_signal && (!payload || *payload != Value{*ctx.wait_signal}) &&
            (!signal || *signal != Value{*ctx.wait_signal})) { wait(); return; }
    }
    if (event.kind == EventKind::UserInput || event.kind == EventKind::SubtaskCompleted ||
        event.kind == EventKind::TimerFired || event.kind == EventKind::ExternalSignal) {
        if (const auto* payload = std::get_if<Value>(&event.payload)) {
            task.set_fact("loop.event", Value::Object{{"kind", static_cast<int>(event.kind)}, {"payload", *payload}});
        }
    }
    if (outstanding()) { wait(); return; }
    decide();
}

LoopCore::LoopCore(LoopDependencies deps)
    : LoopCore(std::move(static_cast<StepDriverDependencies&>(deps)),
        [&policy = deps.decision_policy](TaskMachine&, const decision::DecisionInput& input, SteadyTimePoint) {
            auto result = policy.decide(input);
            return result.ok() ? Result<DriverStep>::success(std::move(result).value())
                               : Result<DriverStep>::failure(result.error());
        }) {}

LoopCore::LoopCore(StepDriverDependencies deps, DriverStepFn step)
    : impl_(std::make_unique<Impl>(std::move(deps), std::move(step))) {}
LoopCore::~LoopCore() = default;

void LoopCore::on_task_event(TaskMachine& task, const Event& event, SteadyTimePoint now) {
    on_scheduled_event(task, event, now, task.cancel_token());
}

void LoopCore::on_scheduled_event(TaskMachine& task, const Event& event, SteadyTimePoint now,
                                  const CancelToken& scheduler_cancel) {
    const auto snap = task.snapshot(now);
    const auto& id = snap.task().task_id;
    Context* ctx;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto inserted = impl_->contexts.try_emplace(id);
        auto& slot = inserted.first->second;
        if (inserted.second) slot = std::make_unique<Context>();
        ctx = slot.get();
    }
    if (!ctx) return;
    Impl::Turn{*impl_, task, *ctx, id, snap.task().session_id, now, scheduler_cancel}.run(event);
    if (ctx->finished) {
        std::unique_ptr<Context> retired;
        std::lock_guard<std::mutex> lock(impl_->mutex);
        retired = std::move(impl_->contexts.find(id)->second);
    }
}

bool LoopCore::submit_confirmation(const TaskId& id, const EventId& prompt, const OperationId& operation,
                                   tool::ConfirmationRecord record) {
    auto event = event_for(id, EventKind::UserConfirmation);
    event.operation_id = operation;
    event.payload = Value::Object{{"prompt_id", prompt.value}, {"approved", record.approved},
                                  {"goal_revision", std::to_string(record.goal_revision.value())}};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->issued.find(id);
        if (it == impl_->issued.end() || it->second.id != prompt || it->second.operation != operation ||
            it->second.info.goal_revision != record.goal_revision || it->second.answer ||
            record.approved_by.empty()) return false;
        it->second.answer = std::move(record);
    }
    if (impl_->deps.event_sink.post_event(std::move(event))) return true;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->issued.find(id);
    if (it != impl_->issued.end() && it->second.id == prompt) it->second.answer.reset();
    return false;
}

}  // namespace concrete::runtime
