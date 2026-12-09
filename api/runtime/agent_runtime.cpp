#include <concrete/api/agent_runtime.hpp>

#include <limits>
#include <map>
#include <mutex>

namespace concrete::api {
using namespace concrete::core;
using runtime::TaskCreateParams;
namespace {
bool ready(ReadinessState s) {
    return s == ReadinessState::CoreReady || s == ReadinessState::ModelReady || s == ReadinessState::ServiceReady;
}
Error closed() { return {ErrorCode::ResourceUnavailable, "Agent runtime is not accepting tasks"}; }
Error binding_error() { return {ErrorCode::GuardRejected, "Reply does not match the pending confirmation"}; }
const std::string* string_field(const Value& value, const char* key) {
    const auto* obj = value.get_if<Value::Object>();
    if (!obj) return nullptr;
    const auto it = obj->find(key);
    return it == obj->end() ? nullptr : it->second.get_if<std::string>();
}
}

struct AgentRuntime::Impl {
    explicit Impl(AgentRuntimeDependencies deps) : deps(std::move(deps)) {}
    AgentRuntimeDependencies deps;
    mutable std::mutex mutex;
    ReadinessState state = ReadinessState::Uninitialized;
    std::uint64_t sequence = 0;
    std::map<TaskId, std::shared_ptr<IOutputObserver>> observers;
    std::map<TaskId, OutputDirective> prompts;

    Result<TaskId> allocate() {
        std::lock_guard<std::mutex> lock(mutex);
        if (!ready(state)) return Result<TaskId>::failure(closed());
        if (sequence == std::numeric_limits<std::uint64_t>::max())
            return Result<TaskId>::failure({ErrorCode::ResourceUnavailable, "Task IDs exhausted"});
        return Result<TaskId>::success({"agent/" + std::to_string(++sequence)});
    }
    const ModeDriverBinding* binding(ExecutionMode mode) const {
        if (mode == ExecutionMode::Loop) return &deps.loop_driver;
        if (mode == ExecutionMode::Pipeline && deps.pipeline_driver) return &*deps.pipeline_driver;
        return nullptr;
    }
    Result<runtime::TaskSubmission> submission(const SubmitTaskRequest& r, const TaskSnapshot* parent) {
        using R = Result<runtime::TaskSubmission>;
        auto id = allocate();
        if (!id.ok()) return R::failure(id.error());
        const auto mode = deps.router ? deps.router->select(r, parent) : r.requested_mode.value_or(ExecutionMode::Loop);
        const auto* driver = binding(mode);
        if (!driver) return R::failure({ErrorCode::ResourceUnavailable, "Requested execution mode is not supported",
                                        "agent_runtime.unsupported_mode"});
        TaskCreateParams p;
        p.task_id = std::move(id).value();
        p.session_id = r.session_id;
        p.goal = r.goal;
        p.priority = r.priority;
        p.mode = mode;
        p.budget = r.budget;
        p.deadline = r.deadline;
        p.allow_cloud_upload = r.allow_cloud_upload;
        p.created_at = deps.now();
        p.trace = r.trace;
        return R::success({std::move(p), driver->driver});
    }
    Result<void> post(const TaskId& id, EventKind kind, Value payload = {}, std::optional<OperationId> op = {}) {
        auto snap = deps.scheduler.query_task(id);
        if (!snap.ok()) return Result<void>::failure(snap.error());
        if (is_terminal(snap.value().task().state))
            return Result<void>::failure({ErrorCode::IllegalStateTransition, "Task is terminal"});
        Event e;
        e.kind = kind;
        e.task_id = id;
        e.source = EventSource::User;
        e.payload = std::move(payload);
        e.operation_id = std::move(op);
        if (!deps.scheduler.post_event(std::move(e))) return Result<void>::failure(closed());
        return Result<void>::success();
    }
};

AgentRuntime::AgentRuntime(AgentRuntimeDependencies deps) : impl_(std::make_unique<Impl>(std::move(deps))) {}
AgentRuntime::~AgentRuntime() { shutdown(); }
ReadinessState AgentRuntime::readiness() const noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state;
}
Result<void> AgentRuntime::set_readiness(ReadinessState state) {
    if (state == ReadinessState::Stopped) { shutdown(); return Result<void>::success(); }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (state < impl_->state || (state != ReadinessState::Stopping && !ready(state) && state != ReadinessState::Uninitialized))
        return Result<void>::failure({ErrorCode::IllegalStateTransition, "Invalid readiness transition"});
    impl_->state = state;
    return Result<void>::success();
}
void AgentRuntime::shutdown() noexcept {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == ReadinessState::Stopped) return;
        impl_->state = ReadinessState::Stopping;
    }
    if (!impl_->deps.scheduler.shutdown(CancelReason::SystemShutdown)) return;
    decltype(impl_->observers) retired;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    retired.swap(impl_->observers);
    impl_->prompts.clear();
    impl_->state = ReadinessState::Stopped;
}
Result<SubmitTaskReceipt> AgentRuntime::submit_task(const SubmitTaskRequest& r, std::shared_ptr<IOutputObserver> observer) {
    using R = Result<SubmitTaskReceipt>;
    auto submission = impl_->submission(r, nullptr);
    if (!submission.ok()) return R::failure(submission.error());
    const auto id = submission.value().params.task_id;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!ready(impl_->state)) return R::failure(closed());
        if (observer) impl_->observers.emplace(id, observer);
    }
    auto admitted = impl_->deps.scheduler.submit_tasks({std::move(submission).value()});
    if (!admitted.ok()) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->observers.erase(id);
        return R::failure(admitted.error());
    }
    return R::success({id, r.session_id, GoalRevision{1}, TaskState::Pending});
}
void AgentRuntime::emit_output(const OutputDirective& directive) {
    std::shared_ptr<IOutputObserver> recipient;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->observers.find(directive.task_id);
        if (it != impl_->observers.end()) recipient = it->second;
        if (directive.kind == OutputDirectiveKind::ConfirmationPrompt)
            impl_->prompts.insert_or_assign(directive.task_id, directive);
        if (directive.kind == OutputDirectiveKind::TaskFinished) {
            impl_->prompts.erase(directive.task_id);
            impl_->observers.erase(directive.task_id);
        }
    }
    if (recipient) recipient->on_directive(directive);
    if (impl_->deps.observer && impl_->deps.observer != recipient) impl_->deps.observer->on_directive(directive);
}
Result<GoalRevision> AgentRuntime::update_goal(const UpdateGoalRequest& r) {
    return impl_->deps.scheduler.update_goal(r.task_id, r.goal, r.expected_goal_revision);
}
Result<void> AgentRuntime::cancel_task(const TaskId& id, CancelReason reason) {
    return impl_->deps.scheduler.cancel_task(id, reason);
}
Result<void> AgentRuntime::suspend_task(const TaskId& id) { return impl_->post(id, EventKind::SuspendRequested); }
Result<void> AgentRuntime::resume_task(const TaskId& id) { return impl_->post(id, EventKind::ResumeRequested); }
Result<void> AgentRuntime::submit_user_input(const TaskId& id, const Value& value, std::optional<OperationId> op) {
    return impl_->post(id, EventKind::UserInput, value, std::move(op));
}
Result<TaskSnapshot> AgentRuntime::query_task(const TaskId& id) const { return impl_->deps.scheduler.query_task(id); }

Result<void> AgentRuntime::submit_confirmation(const ConfirmationReply& reply) {
    using R = Result<void>;
    auto snap = query_task(reply.task_id);
    if (!snap.ok()) return R::failure(snap.error());
    const auto& task = snap.value().task();
    if (reply.goal_revision != task.goal_revision) return R::failure({ErrorCode::VersionMismatch, "Goal changed"});
    OutputDirective prompt;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->prompts.find(reply.task_id);
        if (it == impl_->prompts.end()) return R::failure(binding_error());
        prompt = it->second;
    }
    auto id = string_field(prompt.payload, "prompt_id");
    auto revision = string_field(prompt.payload, "goal_revision");
    if (is_terminal(task.state) || !id || *id != reply.prompt_id.value || prompt.operation_id != reply.operation_id ||
        !revision || *revision != std::to_string(reply.goal_revision.value())) return R::failure(binding_error());
    const auto now = impl_->deps.now();
    auto record = impl_->deps.authenticate ? impl_->deps.authenticate(reply, snap.value(), now) : std::nullopt;
    if (!record || record->approved_by.empty()) return R::failure({ErrorCode::Unauthorized, "Host authentication required"});
    auto tool_id = string_field(prompt.payload, "tool_id");
    auto version = string_field(prompt.payload, "tool_version");
    auto args = string_field(prompt.payload, "arguments_fingerprint");
    if (!tool_id || !version || !args || *tool_id != record->tool_id ||
        (!version->empty() && *version != record->tool_version) || record->tool_version.empty() ||
        *args != record->arguments_fingerprint || record->approved != reply.approved ||
        record->goal_revision != reply.goal_revision || record->expires_at <= now) return R::failure(binding_error());
    const auto* driver = impl_->binding(task.mode);
    if (!driver || !driver->submit_confirmation ||
        !driver->submit_confirmation(reply.task_id, reply.prompt_id, reply.operation_id, std::move(*record)))
        return R::failure(binding_error());
    return R::success();
}

Result<std::vector<TaskId>> AgentRuntime::spawn_subtasks(const Operation& op, const DelegateProposal& proposal) {
    return spawn_subtasks(op, proposal, proposal.target_mode);
}
Result<std::vector<TaskId>> AgentRuntime::spawn_subtasks(const Operation& op, const DelegateProposal& proposal,
                                                        std::optional<ExecutionMode> mode) {
    using R = Result<std::vector<TaskId>>;
    if (op.kind != OperationKind::Delegate || proposal.goals.empty() || proposal.join_policy < JoinPolicy::Any ||
        proposal.join_policy > JoinPolicy::BestEffort) return R::failure({ErrorCode::InvalidArgument, "Invalid delegation"});
    auto parent = query_task(op.task_id);
    if (!parent.ok()) return R::failure(parent.error());
    const auto& live = parent.value().task();
    if (live.goal_revision != op.goal_revision) return R::failure({ErrorCode::VersionMismatch, "Delegate is stale"});
    const auto& left = parent.value().remaining_budget();
    if ((left.delegation_depth && !*left.delegation_depth) || (left.subtasks && proposal.goals.size() > *left.subtasks))
        return R::failure({ErrorCode::BudgetExhausted, "Parent delegation budget exhausted"});
    std::vector<runtime::TaskSubmission> children;
    std::vector<TaskId> ids;
    for (const auto& goal : proposal.goals) {
        SubmitTaskRequest request{live.session_id, goal, live.priority, mode, proposal.child_budget,
                                  live.deadline, live.allow_cloud_upload, {}};
        auto child = impl_->submission(request, &parent.value());
        if (!child.ok()) return R::failure(child.error());
        ids.push_back(child.value().params.task_id);
        children.push_back(std::move(child).value());
    }
    if (!ready(readiness())) return R::failure(closed());
    auto admitted = impl_->deps.scheduler.submit_tasks(std::move(children),
            runtime::DelegationGroup{op.task_id, op.goal_revision, op.operation_id, proposal.join_policy});
    if (!admitted.ok()) return R::failure(admitted.error());
    return R::success(std::move(ids));
}
}  // namespace concrete::api
