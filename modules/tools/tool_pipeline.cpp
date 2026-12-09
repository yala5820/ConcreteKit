#include <concrete/modules/tools/tool_pipeline.hpp>
#include <concrete/modules/tools/schema_validator.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <mutex>
#include <utility>

namespace concrete::modules::tools {
namespace {
using Code = core::ErrorCode;
using Status = core::OperationStatus;
using Invocation = tool::ToolInvocationStatus;
using Kind = tool::GuardVerdictKind;
using Result = core::Result<tool::ToolExecutionResult>;
using Lease = std::optional<resource::ResourceLease>;
using Release = resource::LeaseReleaseKind;

Result rejected(Code code) {
    return Result::success({Invocation::Rejected, {Kind::Deny, code, {}}, {}, {}, {}});
}

Result guarded(governance::GuardEvaluationResult evaluation) {
    const auto status = evaluation.outcome.kind == Kind::RequireConfirmation ?
        Invocation::ConfirmationRequired : Invocation::Rejected;
    return Result::success({status, std::move(evaluation.outcome), std::move(evaluation.confirmation_prompt), {}, {}});
}

Code interrupted(const tool::ToolCall& call, core::SteadyTimePoint now) {
    if (call.cancel_token.is_cancelled()) return Code::Cancelled;
    if (call.deadline.is_expired(now)) return Code::Timeout;
    return Code::Ok;
}

// A snapshot version promises immutable bindings. Fail closed if a caller
// republishes different execution metadata under the same tool version.
bool same_binding(const tool::ToolDescriptor& a, const tool::ToolDescriptor& b) {
    return a.tool_id == b.tool_id && a.tool_version == b.tool_version && a.input_schema == b.input_schema &&
           a.risk_level == b.risk_level && a.required_permissions == b.required_permissions &&
           a.confirmation_policy == b.confirmation_policy && a.side_effect == b.side_effect &&
           a.default_timeout == b.default_timeout && a.supports_idempotency_key == b.supports_idempotency_key;
}

Result present(const tool::ToolCall& call, tool::OperationReceipt receipt, const IToolResultRenderer& renderer,
               tool::MonotonicGuardOutcome outcome) {
    const auto status = receipt.status == Status::Accepted ? Invocation::Accepted : Invocation::Executed;
    tool::ToolExecutionResult result{status, std::move(outcome), {}, std::move(receipt), {}};
    if (status == Invocation::Executed) {
        auto view = renderer.render(call, *result.receipt);
        if (view.call_id != call.call_id || view.tool_id != call.tool_id) {
            view.call_id = call.call_id;
            view.tool_id = call.tool_id;
            if (!view.render_error) view.render_error = core::Error{Code::InternalError, "Renderer returned unrelated IDs"};
        }
        result.model_view = std::move(view);
    }
    return Result::success(std::move(result));
}
}  // namespace

// A proxy is stable per downstream sink so even duplicate and post-terminal
// callbacks can be forwarded after the operation's accounting entry is gone.
class ToolPipeline::Operations {
    class Proxy final : public tool::IToolReceiptSink {
    public:
        Proxy(Operations& owner, tool::IToolReceiptSink& target) : owner_(owner), target_(target) {}
        void on_receipt(tool::OperationReceipt receipt) noexcept override {
            owner_.observe(receipt, this);
            std::unique_lock<std::mutex> lock(mutex_);
            pending_.push_back(std::move(receipt));
            if (delivering_) return;
            delivering_ = true;
            // One caller drains the queue. Downstream code can re-enter this
            // sink (including from another thread) without holding our lock.
            while (!pending_.empty()) {
                auto next = std::move(pending_.front());
                pending_.pop_front();
                lock.unlock();
                target_.on_receipt(std::move(next));
                lock.lock();
            }
            delivering_ = false;
        }
    private:
        Operations& owner_;
        tool::IToolReceiptSink& target_;
        std::mutex mutex_;
        std::deque<tool::OperationReceipt> pending_;
        bool delivering_ = false;
    };

    struct Entry {
        tool::IToolExecutor* executor;
        Proxy* proxy;
        Lease lease;
        std::optional<resource::LeaseId> lease_id;
        bool dispatching = false;
        bool cancel_requested = false;
        bool releasing_unconfirmed = false;
        bool stopped_during_release = false;
    };

public:
    explicit Operations(resource::IResourceManager* manager) : manager_(manager) {}
    bool reserve(const core::OperationId& id, tool::IToolExecutor& executor,
                 tool::IToolReceiptSink* target, tool::IToolReceiptSink*& sink) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (entries_.count(id)) return false;
        Proxy* proxy = nullptr;
        if (target) {
            auto& slot = proxies_[target];
            if (!slot) slot = std::make_unique<Proxy>(*this, *target);
            proxy = slot.get();
        }
        entries_.emplace(id, Entry{&executor, proxy, {}, {}});
        sink = proxy;
        return true;
    }

    void attach(const core::OperationId& id, Lease lease) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& entry = entries_.find(id)->second;
        entry.lease_id = lease->lease_id();
        entry.lease = std::move(lease);
    }

    bool begin_dispatch(const core::OperationId& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = entries_.find(id);
        if (it == entries_.end() || it->second.cancel_requested) return false;
        it->second.dispatching = true;
        return true;
    }

    void cancel(const core::OperationId& id) {
        tool::IToolExecutor* executor;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = entries_.find(id);
            if (it == entries_.end()) return;
            it->second.cancel_requested = true;
            if (!it->second.dispatching) return;
            executor = it->second.executor;
        }
        executor->request_cancel(id);
    }

    void observe(const tool::OperationReceipt& receipt, Proxy* origin = nullptr) {
        if (receipt.backend_stopped_confirmed)
            settle(receipt.operation_id, Release::BackendStoppedConfirmed, origin);
        else if (core::is_terminal(receipt.status)) {
            settle(receipt.operation_id, Release::Unconfirmed, origin, unresolved(receipt.status));
        }
    }

    static bool unresolved(Status status) {
        return status == Status::Unknown || status == Status::Cancelled || status == Status::TimedOut;
    }

    void settle(const core::OperationId& id, Release kind, Proxy* origin = nullptr, bool await_stop = false) {
        Lease lease;
        std::optional<resource::LeaseId> confirm_id;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = entries_.find(id);
            if (it == entries_.end() || (origin && origin != it->second.proxy)) return;
            auto& entry = it->second;
            if (!entry.dispatching && kind != Release::UnusedRollback) return;
            if (entry.releasing_unconfirmed) {
                if (kind == Release::BackendStoppedConfirmed) entry.stopped_during_release = true;
                return;
            }
            lease = std::exchange(entry.lease, std::nullopt);
            if (kind == Release::Unconfirmed && (entry.lease_id || await_stop)) {
                if (!lease) return;  // Still cancellable while awaiting stop evidence.
                entry.releasing_unconfirmed = true;
            } else {
                if (kind == Release::BackendStoppedConfirmed && !lease) confirm_id = entry.lease_id;
                entries_.erase(it);
            }
        }
        // A release can grant another waiter and re-enter the pipeline.
        if (lease) {
            if (kind == Release::UnusedRollback) lease->release_unused();
            else {
                if (kind == Release::BackendStoppedConfirmed) lease->confirm_backend_stopped();
                lease->release();
            }
        }
        if (lease && kind == Release::Unconfirmed) {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = entries_.find(id);  // Retained while release was in progress.
            it->second.releasing_unconfirmed = false;
            if (it->second.stopped_during_release) {
                confirm_id = it->second.lease_id;
                entries_.erase(it);
            }
        }
        if (confirm_id) manager_->confirm_backend_stopped(*confirm_id, id);
    }

private:
    resource::IResourceManager* manager_;
    std::mutex mutex_;
    std::map<core::OperationId, Entry> entries_;
    std::map<tool::IToolReceiptSink*, std::unique_ptr<Proxy>> proxies_;
};

ToolPipeline::ToolPipeline(ToolPipelineDependencies dependencies)
    : dependencies_(std::move(dependencies)), operations_(std::make_unique<Operations>(dependencies_.resource_manager)) {}
ToolPipeline::~ToolPipeline() = default;

void ToolPipeline::request_cancel(const core::OperationId& id) noexcept { operations_->cancel(id); }
void ToolPipeline::reconcile_receipt(const tool::OperationReceipt& receipt) noexcept { operations_->observe(receipt); }

Result ToolPipeline::invoke(const tool::ToolCall& call, const tool::ToolSnapshot& proposed_tools,
                            const tool::SubmissionContext& submission, tool::IToolReceiptSink* target) {
    // Measure elapsed work in the submission's clock domain, including time in admit/execute.
    const auto entered = std::chrono::steady_clock::now();
    const auto now = [&] {
        const auto elapsed = std::chrono::steady_clock::now() - entered;
        return submission.now > core::SteadyTimePoint::max() - elapsed ?
            core::SteadyTimePoint::max() : submission.now + elapsed;
    };
    if (call.call_id.empty() || call.tool_id.empty() || call.operation_id.value.empty())
        return Result::failure({Code::InvalidArgument, "Missing tool call identity"});
    const auto* proposed = proposed_tools.find(call.tool_id);
    if (!proposed || call.tool_snapshot_version != proposed_tools.version() ||
        (!call.tool_version.empty() && proposed->tool_version != call.tool_version))
        return Result::failure({Code::VersionMismatch, "Invalid proposed tool binding"});

    const auto& task = submission.current_task.task();
    if (task.task_id != call.task_id || task.goal_revision != call.goal_revision) return rejected(Code::StaleDecision);
    if (core::is_terminal(task.state)) return rejected(Code::IllegalStateTransition);
    if (auto code = interrupted(call, submission.now); code != Code::Ok) return rejected(code);
    const auto* live = submission.current_tools.find(call.tool_id);
    const auto* desc = dependencies_.registry.find(call.tool_id);
    if (submission.current_tools.version() != proposed_tools.version() || !live || !desc ||
        !same_binding(*proposed, *desc) || !same_binding(*live, *desc))
        return rejected(Code::VersionMismatch);

    auto valid = SchemaValidator::validate(desc->input_schema, call.arguments);
    if (!valid.ok()) return Result::failure(valid.error());
    tool::ToolCall bound = call;
    bound.tool_version = desc->tool_version;
    if (dependencies_.host_argument_binder) {
        auto bindings = dependencies_.host_argument_binder(bound, *desc, submission);
        if (!bindings.ok()) return Result::failure(bindings.error());
        for (auto& [key, value] : bindings.value()) bound.host_bound_arguments.insert_or_assign(key, std::move(value));
    }

    const tool::GuardContext context{bound, *desc, submission.current_task, submission.current_granted_permissions,
                                     submission.live_environment_facts, submission.confirmation};
    auto evaluation = dependencies_.guard_chain.evaluate(context, submission.now);
    if (evaluation.outcome.kind != Kind::Allow) return guarded(std::move(evaluation));

    const auto binding = dependencies_.executors.find(call.tool_id);
    if (binding == dependencies_.executors.end() || !binding->second)
        return Result::failure({Code::NotFound, "No executor for tool"});
    auto& executor = *binding->second;
    const auto remaining = bound.deadline.remaining(submission.now);
    if (desc->default_timeout && (!remaining || *desc->default_timeout < *remaining))
        bound.deadline = core::Deadline::after(*desc->default_timeout, submission.now);

    tool::IToolReceiptSink* sink = nullptr;
    if (!operations_->reserve(bound.operation_id, executor, target, sink)) return rejected(Code::StaleDecision);
    const auto rollback = [&] { operations_->settle(bound.operation_id, Release::UnusedRollback); };
    const bool has_lease = dependencies_.resource_manager && dependencies_.resource_request_builder;
    if (has_lease) {
        auto req = dependencies_.resource_request_builder(bound, *desc, submission);
        req.operation_id = bound.operation_id;
        req.task_id = bound.task_id;
        req.cancel_token = bound.cancel_token;
        req.deadline = bound.deadline;
        auto admitted = dependencies_.resource_manager->admit(req);
        if (!admitted.ok()) {
            rollback();
            return rejected(Code::ResourceUnavailable);
        }
        auto& decision = admitted.value();
        auto& lease = decision.lease;
        if (decision.status != resource::AdmissionStatus::Granted || !lease || !lease->is_active() ||
            lease->operation_id() != bound.operation_id) {
            if (lease) lease->release_unused();
            rollback();
            return rejected(Code::ResourceUnavailable);
        }
        operations_->attach(bound.operation_id, std::move(lease));
    }
    const auto& renderer = dependencies_.renderer ? *dependencies_.renderer : default_renderer_;
    const auto limit = std::max<std::size_t>(dependencies_.retry_policy.max_attempts, 1);
    std::optional<tool::OperationReceipt> previous;
    const auto finish_previous = [&] {
        operations_->settle(bound.operation_id, previous->backend_stopped_confirmed ?
                            Release::BackendStoppedConfirmed : Release::Unconfirmed, nullptr,
                            Operations::unresolved(previous->status));
        return present(bound, std::move(*previous), renderer, std::move(evaluation.outcome));
    };
    for (std::size_t attempt = 1; ; ++attempt) {
        const auto dispatch_time = now();
        if (auto code = interrupted(bound, dispatch_time); code != Code::Ok) {
            if (previous) return finish_previous();
            rollback();
            return rejected(code);
        }
        if (attempt > 1 || has_lease) {
            auto rechecked = dependencies_.guard_chain.evaluate(context, dispatch_time);
            if (rechecked.outcome.kind != Kind::Allow) {
                if (previous) return finish_previous();
                rollback();
                return guarded(std::move(rechecked));
            }
        }
        // A policy or live precondition can take long enough for approval to expire.
        const auto checked_at = now();
        if (submission.confirmation && checked_at >= submission.confirmation->expires_at) {
            if (previous) return finish_previous();
            rollback();
            return guarded(dependencies_.guard_chain.evaluate(context, checked_at));
        }
        auto stop = interrupted(bound, checked_at);
        if (stop == Code::Ok && !operations_->begin_dispatch(bound.operation_id)) stop = Code::Cancelled;
        if (stop != Code::Ok) {
            if (previous) return finish_previous();
            rollback();
            return rejected(stop);
        }
        auto res = executor.execute(bound, sink);
        if (!res.ok()) {
            if (attempt < limit && res.error().retryable && interrupted(bound, now()) == Code::Ok) continue;
            if (previous) return finish_previous();
            rollback();
            return Result::failure(res.error());
        }
        auto receipt = std::move(res).value();
        if (receipt.status == Status::Accepted)
            return present(bound, std::move(receipt), renderer, std::move(evaluation.outcome));
        const bool retry = attempt < limit && core::can_auto_retry(desc->side_effect, receipt.status) &&
            receipt.error && receipt.error->retryable && interrupted(bound, now()) == Code::Ok &&
            (!has_lease || receipt.backend_stopped_confirmed);
        previous = std::move(receipt);
        if (!retry) return finish_previous();
    }
}

}  // namespace concrete::modules::tools
