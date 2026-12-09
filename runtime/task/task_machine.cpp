#include <concrete/runtime/task/task_machine.hpp>

#include <algorithm>
#include <limits>
#include <utility>
#include <variant>

namespace concrete::runtime {
using namespace concrete::core;

namespace {

Result<void> check_tool_snapshot(const ToolCallProposal& call, std::optional<ToolSnapshotVersion> active) {
    if (call.tool_snapshot_version) {
        if (call.tool_snapshot_version != active) {
            return Result<void>::failure({ErrorCode::VersionMismatch, "Tool snapshot is no longer active"});
        }
    } else if (call.model_call_id || call.source_inference_operation_id) {
        return Result<void>::failure({ErrorCode::VersionMismatch, "Model tool call requires its inference snapshot"});
    }
    return Result<void>::success();
}

}  // namespace

Result<TaskMachine> TaskMachine::create(TaskCreateParams params) {
    if (params.task_id.value.empty() || params.session_id.value.empty()) {
        return Result<TaskMachine>::failure({ErrorCode::InvalidArgument, "Task and session IDs are required"});
    }
    return Result<TaskMachine>::success(TaskMachine{std::move(params)});
}

TaskMachine::TaskMachine(TaskCreateParams params)
    : created_at_(params.created_at), task_cancel_(params.parent_cancel.value_or(CancelToken{})),
      generation_cancel_(task_cancel_.token()), control_(params.control_policy), operations_(params.task_id) {
    task_.task_id = std::move(params.task_id);
    task_.session_id = std::move(params.session_id);
    task_.parent_task_id = std::move(params.parent_task_id);
    task_.goal = std::move(params.goal);
    task_.goal_revision = GoalRevision{1};
    task_.priority = params.priority;
    task_.mode = params.mode;
    task_.deadline = params.deadline;
    task_.budget = params.budget;
    task_.allow_cloud_upload = params.allow_cloud_upload;
    task_.facts = std::move(params.initial_facts);
    if (params.trace) {
        trace_ = params.trace->child_span(telemetry::SpanId{task_.task_id.value}, created_at_);
        trace_->session_id = task_.session_id;
        trace_->task_id = task_.task_id;
        trace_->step_id.reset();
        trace_->operation_id.reset();
    }
}

std::optional<telemetry::TraceContext> TaskMachine::operation_trace(const Operation& op, SteadyTimePoint now) const {
    if (!trace_) return {};
    auto span = trace_->child_span(telemetry::SpanId{op.operation_id.value}, now);
    span.step_id = op.step_id;
    span.operation_id = op.operation_id;
    return span;
}

Duration TaskMachine::elapsed(SteadyTimePoint now) const {
    if (is_terminal(task_.state)) return task_.usage.elapsed;
    // Deadline's difference clamps negative durations and saturates at Duration::max().
    return std::max(task_.usage.elapsed, *Deadline::at(now).remaining(created_at_));
}

Result<void> TaskMachine::change_state(TaskState next, SteadyTimePoint now) {
    if (!can_transition(task_.state, next)) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Invalid task state transition"});
    }
    task_.usage.elapsed = elapsed(now);
    task_.state = next;
    return Result<void>::success();
}

Result<void> TaskMachine::transition_to(TaskState next, SteadyTimePoint now) {
    if (next == TaskState::Cancelled) return cancel(CancelReason::UserRequested, now);
    if (next == TaskState::Failed) return fail({ErrorCode::InternalError, "Task failed"}, now);
    return change_state(next, now);
}

Result<void> TaskMachine::start(SteadyTimePoint now) {
    if (task_.state != TaskState::Pending) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Only pending tasks can start"});
    }
    return change_state(TaskState::Running, now);
}

Result<void> TaskMachine::enter_waiting(SteadyTimePoint now) { return change_state(TaskState::Waiting, now); }

Result<void> TaskMachine::wake(SteadyTimePoint now) {
    if (task_.state != TaskState::Waiting) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Only waiting tasks can wake"});
    }
    return change_state(TaskState::Running, now);
}

Result<void> TaskMachine::suspend(SteadyTimePoint now) { return change_state(TaskState::Suspended, now); }

Result<void> TaskMachine::resume(SteadyTimePoint now) {
    if (task_.state != TaskState::Suspended) {
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Only suspended tasks can resume"});
    }
    return change_state(TaskState::Running, now);
}

Result<void> TaskMachine::complete(SteadyTimePoint now) { return change_state(TaskState::Completed, now); }

Result<void> TaskMachine::fail(Error error, SteadyTimePoint now) {
    auto result = change_state(TaskState::Failed, now);
    if (result.ok()) task_.terminal_error = std::move(error);
    return result;
}

Result<void> TaskMachine::cancel(CancelReason reason, SteadyTimePoint now) {
    if (reason == CancelReason{}) return Result<void>::failure({ErrorCode::InvalidArgument, "Missing cancel reason"});
    auto result = change_state(TaskState::Cancelled, now);
    if (result.ok()) {
        task_cancel_.cancel(reason);
        task_.cancel_reason = task_cancel_.token().reason();
    }
    return result;
}

Result<GoalRevision> TaskMachine::update_goal(TaskGoal new_goal, std::optional<GoalRevision> expected_revision,
                                              SteadyTimePoint now) {
    using R = Result<GoalRevision>;
    if (is_terminal(task_.state)) return R::failure({ErrorCode::IllegalStateTransition, "Task is terminal"});
    if (expected_revision && *expected_revision != task_.goal_revision) {
        return R::failure({ErrorCode::VersionMismatch, "Goal revision has changed"});
    }
    const auto next = task_.goal_revision.next();
    if (!next) return R::failure({ErrorCode::VersionMismatch, "Goal revision space exhausted"});
    CancelSource next_generation{task_cancel_.token()};
    if (task_.state == TaskState::Waiting) {
        auto result = wake(now);
        if (!result.ok()) return R::failure(result.error());
    }
    generation_cancel_.cancel(CancelReason::SupersededByGoalUpdate);
    generation_cancel_ = std::move(next_generation);
    task_.goal = std::move(new_goal);
    task_.goal_revision = *next;
    control_.record_progress();
    return R::success(*next);
}

Result<void> TaskMachine::validate_decision(const Decision& decision) const {
    if (decision.based_on_goal_revision != task_.goal_revision) {
        return Result<void>::failure({ErrorCode::StaleDecision, "Decision is based on an obsolete goal"});
    }
    if (task_.plan_revision && decision.based_on_plan_revision && decision.based_on_plan_revision != task_.plan_revision) {
        return Result<void>::failure({ErrorCode::StaleDecision, "Decision is based on an obsolete plan"});
    }
    if (const auto* tool = std::get_if<ToolCallProposal>(&decision.proposal)) {
        return check_tool_snapshot(*tool, active_tool_snapshot_);
    }
    if (const auto* batch = std::get_if<BatchProposal>(&decision.proposal)) {
        for (const auto& item : batch->calls) {
            if (const auto* tool = std::get_if<ToolCallProposal>(&item)) {
                auto checked = check_tool_snapshot(*tool, active_tool_snapshot_);
                if (!checked.ok()) return checked;
            }
        }
    }
    return Result<void>::success();
}

Result<Operation> TaskMachine::prepare_operation(Operation op, std::optional<std::string> model_call_id,
                                                 std::optional<OperationId> source_inference_op) {
    if (task_.state != TaskState::Running) {
        return Result<Operation>::failure({ErrorCode::IllegalStateTransition, "Only running tasks can dispatch"});
    }
    if (task_cancel_.token().is_cancelled()) {
        return Result<Operation>::failure({ErrorCode::Cancelled, "Task cancellation requested"});
    }
    op.task_id = task_.task_id;
    op.goal_revision = task_.goal_revision;
    op.plan_revision = task_.plan_revision;
    op.cancel_token = generation_cancel_.token();
    auto registered = operations_.register_operation(op, std::move(model_call_id), std::move(source_inference_op));
    if (!registered.ok()) return Result<Operation>::failure(registered.error());
    task_.in_flight = operations_.in_flight_summaries();
    return Result<Operation>::success(std::move(op));
}

Result<EventApplyResult> TaskMachine::apply_event(const Event& event, SteadyTimePoint now) {
    using R = Result<EventApplyResult>;
    if (event.task_id && *event.task_id != task_.task_id) {
        return R::failure({ErrorCode::InvalidArgument, "Event for a different task"});
    }
    const auto before = task_.state;
    if (is_terminal(before) && event.kind != EventKind::OperationCompleted) return R::success({});

    EventApplyResult result;
    auto change = Result<void>::success();
    bool ready = false;
    switch (event.kind) {
    case EventKind::OperationCompleted: {
        const auto* obs = std::get_if<Observation>(&event.payload);
        if (!obs || (event.operation_id && *event.operation_id != obs->operation_id)) {
            return R::failure({ErrorCode::InvalidArgument, "Expected a matching completion observation"});
        }
        auto receipt = operations_.apply_observation(*obs, task_.goal_revision, is_terminal(before));
        if (!receipt.ok()) return R::failure(receipt.error());
        result.receipt_result = receipt.value();
        task_.in_flight = operations_.in_flight_summaries();
        // A duplicate may carry a contradictory status; project the verified outcome.
        const auto& recorded = *operations_.find(obs->operation_id)->terminal_observation;
        task_.last_observation = ObservationSummary{recorded.operation_id, recorded.goal_revision,
            recorded.step_id, recorded.status, recorded.error ? recorded.error->message : std::string{},
            result.receipt_result->is_late || recorded.is_late};
        ready = result.receipt_result->should_advance_task;
        break;
    }
    case EventKind::OperationAccepted:
    case EventKind::OperationProgress:
        if (!event.operation_id) return R::failure({ErrorCode::InvalidArgument, "Operation event needs an ID"});
        change = event.kind == EventKind::OperationAccepted
            ? operations_.mark_accepted(*event.operation_id, event.occurred_at)
            : operations_.mark_running(*event.operation_id);
        if (change.ok()) task_.in_flight = operations_.in_flight_summaries();
        break;
    case EventKind::TaskSubmitted:
        change = start(now);
        ready = true;
        break;
    case EventKind::GoalUpdated:
        // update_goal commits the typed goal and wakes an existing waiter.
        ready = before == TaskState::Running;
        break;
    case EventKind::CancelRequested: {
        // A scheduler can signal its parent-linked source while a turn is in
        // progress. The token inherits ParentCancelled; the runtime control
        // event carries the original reason for the task's terminal record.
        auto reason = CancelReason::UserRequested;
        const auto* value = std::get_if<Value>(&event.payload);
        const auto* encoded = value ? value->get_if<std::int64_t>() : nullptr;
        const bool has_reason = event.source == EventSource::Runtime && encoded;
        if (has_reason) {
            if (*encoded < static_cast<int>(CancelReason::UserRequested) ||
                *encoded > static_cast<int>(CancelReason::SystemShutdown)) {
                return R::failure({ErrorCode::InvalidArgument, "Invalid task cancellation reason"});
            }
            reason = static_cast<CancelReason>(*encoded);
        }
        change = cancel(reason, now);
        if (change.ok() && has_reason && task_.cancel_reason == CancelReason::ParentCancelled) {
            task_.cancel_reason = reason;
        }
        break;
    }
    case EventKind::SuspendRequested:
        change = suspend(now);
        break;
    case EventKind::ResumeRequested:
        change = resume(now);
        ready = true;
        break;
    case EventKind::UserInput:
    case EventKind::UserConfirmation:
    case EventKind::SubtaskCompleted:
    case EventKind::ExternalSignal:
    case EventKind::TimerFired:
        ready = true;
        break;
    }
    if (!change.ok()) return R::failure(change.error());
    if (ready && task_.state == TaskState::Waiting) {
        auto woken = wake(now);
        if (!woken.ok()) return R::failure(woken.error());
    }
    result.state_changed = before != task_.state;
    result.can_advance = ready && task_.state == TaskState::Running;
    return R::success(result);
}

void TaskMachine::set_fact(std::string key, Value value) {
    task_.facts.insert_or_assign(std::move(key), std::move(value));
}

void TaskMachine::add_usage(std::uint64_t& counter, std::uint64_t amount, bool bounded) {
    // A finite budget can itself equal UINT64_MAX. Remember usage beyond that limit.
    if (amount > std::numeric_limits<std::uint64_t>::max() - counter) {
        counter = std::numeric_limits<std::uint64_t>::max();
        if (bounded) counter_budget_exceeded_ = true;
    } else {
        counter += amount;
    }
}

void TaskMachine::record_step() {
    add_usage(task_.usage.steps, 1, task_.budget.steps.has_value());
}

void TaskMachine::record_inference(std::uint64_t in_tokens, std::uint64_t out_tokens) {
    const auto& budget = task_.budget;
    add_usage(task_.usage.inferences, 1, budget.inferences.has_value());
    add_usage(task_.usage.input_tokens, in_tokens, budget.input_tokens || budget.total_tokens);
    add_usage(task_.usage.output_tokens, out_tokens, budget.output_tokens || budget.total_tokens);
}

void TaskMachine::record_retry() {
    add_usage(task_.usage.retries, 1, task_.budget.retries.has_value());
}

void TaskMachine::record_subtask_spawned() {
    add_usage(task_.usage.subtasks, 1, task_.budget.subtasks.has_value());
}

AdvanceCheckResult TaskMachine::allow_advance(SteadyTimePoint now) {
    task_.usage.elapsed = elapsed(now);
    auto result = control_.allow_advance(task_, task_cancel_.token(), now);
    if (result.allowed && counter_budget_exceeded_) {
        return {false, Error{ErrorCode::BudgetExhausted, "Task usage exceeds its representable budget"},
                CancelReason::BudgetExhausted};
    }
    return result;
}

TaskSnapshot TaskMachine::snapshot(SteadyTimePoint now) const {
    const auto duration = elapsed(now);
    if (duration == task_.usage.elapsed) return TaskSnapshot{task_};
    Task copy = task_;
    copy.usage.elapsed = duration;
    return TaskSnapshot{copy};
}

}  // namespace concrete::runtime
