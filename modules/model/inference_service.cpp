#include <concrete/modules/model/inference_service.hpp>
#include "exchange.hpp"

#include <algorithm>
#include <set>

namespace concrete::modules::model {
namespace cm = concrete::model;
namespace res = concrete::resource;
using detail::Reply;
using core::ErrorCode;
namespace {
class TimedObserver final : public cm::IStreamObserver {
public:
    TimedObserver(cm::IStreamObserver* sink, const detail::Clock& now, core::SteadyTimePoint entered)
        : sink_(sink), now_(now), entered_(entered) {}
    void on_event(const cm::StreamEvent& event) override {
        started_ = true;
        if (const auto* completed = std::get_if<cm::StreamCompleted>(&event.payload))
            stopped = completed->response.backend_stopped_confirmed;
        else if (const auto* failed = std::get_if<cm::StreamFailed>(&event.payload)) stopped = failed->backend_stopped_confirmed;
        else if (const auto* cancelled = std::get_if<cm::StreamCancelled>(&event.payload)) stopped = cancelled->backend_stopped_confirmed;
        else {
            const auto* text = std::get_if<cm::TextDelta>(&event.payload);
            if (!first_ && (!text || !text->text.empty())) first_ = now_() - entered_;
            sink_->on_event(event);
            return;
        }
        terminal_ = event;
    }

    void finish(Reply& result, core::SteadyTimePoint dispatched) {
        const auto total = now_() - entered_;
        auto measure = [&](cm::InferenceMetrics& m) {
            const bool backend = m.timing_source == cm::MetricSource::BackendReported ||
                                 m.timing_source == cm::MetricSource::Mixed ||
                (m.timing_source == cm::MetricSource::Unknown &&
                 (m.prefill_time || m.decode_time || m.queue_time || m.time_to_first_token || m.total_time));
            m.queue_time = dispatched - entered_;
            m.total_time = total;
            if (first_) m.time_to_first_token = first_;
            m.timing_source = backend ? cm::MetricSource::Mixed : cm::MetricSource::HostMeasured;
        };
        if (result.ok()) measure(result.value().metrics);
        if (!terminal_) return;
        auto& payload = terminal_->payload;
        if (auto* end = std::get_if<cm::StreamCompleted>(&payload)) {
            if (result.ok()) end->response = result.value();
            else measure(end->response.metrics);
        } else if (auto* failed = std::get_if<cm::StreamFailed>(&payload)) measure(failed->metrics);
        else if (auto* cancelled = std::get_if<cm::StreamCancelled>(&payload)) measure(cancelled->metrics);
        sink_->on_event(*terminal_);
    }
    bool started() const { return started_; }
    bool stopped = false;
private:
    bool started_ = false;
    cm::IStreamObserver* sink_;
    const detail::Clock& now_;
    core::SteadyTimePoint entered_;
    std::optional<core::Duration> first_;
    std::optional<cm::StreamEvent> terminal_;
};

bool unavailable(const core::Error& error) {
    return error.code == ErrorCode::ResourceUnavailable || error.code == ErrorCode::QueueFull ||
           error.code == ErrorCode::NotFound;
}
void cap(std::optional<std::uint64_t>& value, std::optional<std::uint64_t> limit) {
    if (limit && (!value || *value > *limit)) value = limit;
}
}  // namespace

struct InferenceService::State {
    struct Active {
        core::CancelSource cancel;
        cm::IModelProvider* provider = nullptr;
    };
    struct Charge {
        res::LeaseId id;
        bool released = false;
        bool acknowledged = false;
    };
    std::map<std::string, cm::IModelProvider*, std::less<>> providers;
    res::IResourceManager* resources;
    InferenceResourceRequestBuilder builder;
    detail::Clock now;
    std::mutex mutex;
    std::map<cm::ModelRequestId, Active> active;
    std::map<core::OperationId, Charge> charges;

    core::Result<res::ResourceLease> reserve(const cm::ModelRequest& request, const cm::InferenceCapabilities& caps) {
        using Result = core::Result<res::ResourceLease>;
        res::ResourceRequest demand;
        if (builder) demand = builder(request, caps);
        else {
            const auto& pools = resources->device_profile().memory_pools;
            if (pools.size() != 1) return Result::failure({ErrorCode::InvalidArgument, "Select an inference resource pool"});
            demand.pool_name = pools.front().pool_id.value;
            demand.workspace_peak_bytes = caps.peak_workspace_bytes.value_or(0);
            demand.max_output_tokens = request.sampling.max_output_tokens.value_or(0);
        }
        demand.workload_id.value = request.request_id.value;
        demand.task_id = request.task_id;
        demand.operation_id = request.operation_id;
        demand.workload_class = res::WorkloadClass::Inference;
        demand.deadline = request.deadline;
        demand.cancel_token = request.cancel_token;
        auto admitted = resources->admit(demand);
        if (!admitted.ok()) return Result::failure(admitted.error());
        auto& decision = admitted.value();
        if (decision.status == res::AdmissionStatus::Granted && decision.lease && decision.lease->is_active() &&
            decision.lease->operation_id() == request.operation_id) return Result::success(std::move(*decision.lease));
        if (decision.lease) decision.lease->release_unused();
        if (decision.status == res::AdmissionStatus::Queued) resources->cancel_queued(demand.workload_id);
        return Result::failure(decision.rejection_error.value_or(core::Error{ErrorCode::ResourceUnavailable, "No inference lease"}));
    }

    void settle(res::ResourceLease& lease, bool unused, bool stopped) {
        auto op = lease.operation_id();
        auto id = lease.lease_id();
        if (unused) lease.release_unused();
        else {
            if (stopped) lease.confirm_backend_stopped();
            lease.release();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto it = charges.find(op);
            if (unused || stopped) { charges.erase(it); return; }
            it->second.released = true;
            if (!it->second.acknowledged) return;
            charges.erase(it);
        }
        resources->confirm_backend_stopped(id, op);
    }

    Reply attempt(const cm::ModelRequest& request, cm::IModelProvider& provider, cm::IStreamObserver* observer,
                  core::SteadyTimePoint entered, bool& may_retry) {
        res::ResourceLease lease;
        if (resources) {
            auto reserved = reserve(request, provider.capabilities());
            if (!reserved.ok()) {
                may_retry = unavailable(reserved.error());
                return Reply::failure(reserved.error());
            }
            lease = std::move(reserved).value();
        }
        const auto dispatched = now();
        if (auto err = detail::preflight(request, provider.capabilities(), dispatched)) {
            lease.release_unused();
            // A required constraint unsupported by this deployment can still
            // be satisfied by another eligible profile on the same route.
            may_retry = err->code == ErrorCode::InvalidArgument && request.output_constraint.required &&
                !cm::is_supported(request.output_constraint.mode_support(provider.capabilities().structured_output));
            return Reply::failure(*err);
        }
        bool duplicate = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (resources) duplicate = !charges.emplace(request.operation_id, Charge{lease.lease_id()}).second;
            if (!duplicate) active.find(request.request_id)->second.provider = &provider;
        }
        if (duplicate) {
            lease.release_unused();
            return Reply::failure({ErrorCode::InvalidArgument, "Operation already owns a lease"});
        }
        // If host code unwinds during a provider callback the dispatch may
        // already have started. Retain a reconcilable charge in that case.
        struct Dispatch {
            State& state;
            res::ResourceLease& lease;
            const cm::ModelRequestId& id;
            ~Dispatch() {
                if (lease.is_active()) state.settle(lease, false, false);
                std::lock_guard<std::mutex> lock(state.mutex);
                state.active.find(id)->second.provider = nullptr;
            }
        } dispatch{*this, lease, request.request_id};
        TimedObserver timed(observer, now, entered);
        auto result = observer ? provider.infer_stream(request, timed) : provider.infer(request);
        // An arbitrary transport/provider failure cannot prove work never started.
        const bool unused = !result.ok() && !timed.started() && result.error().source == detail::preflight_source;
        may_retry = unused && unavailable(result.error());
        const bool stopped = timed.stopped || (result.ok() && result.value().backend_stopped_confirmed);
        if (result.ok()) result.value().backend_stopped_confirmed = stopped;
        if (resources) settle(lease, unused, stopped);
        timed.finish(result, dispatched);
        return result;
    }
};

Reply reject_before_dispatch(core::Error error) {
    return detail::reject(std::move(error));
}

InferenceService::InferenceService(std::map<std::string, cm::IModelProvider*> providers, res::IResourceManager* resources,
                                   InferenceResourceRequestBuilder builder, detail::Clock now)
    : state_(std::make_unique<State>()) {
    state_->providers.insert(providers.begin(), providers.end());
    state_->resources = resources;
    state_->builder = std::move(builder);
    state_->now = now ? std::move(now) : std::chrono::steady_clock::now;
}
InferenceService::~InferenceService() = default;
const cm::InferenceCapabilities* InferenceService::capabilities(std::string_view profile) const noexcept {
    const auto it = state_->providers.find(profile);
    return it != state_->providers.end() && it->second ? &it->second->capabilities() : nullptr;
}
Reply InferenceService::infer(const cm::ModelRequest& request) {
    cm::RouteDecision route;
    route.model_profile_id = request.model_profile_id;
    return infer_routed(request, route);
}
Reply InferenceService::infer_stream(const cm::ModelRequest& request, cm::IStreamObserver& observer) {
    cm::RouteDecision route;
    route.model_profile_id = request.model_profile_id;
    return infer_routed(request, route, &observer);
}
Reply InferenceService::infer_routed(cm::ModelRequest request, const cm::RouteDecision& route, cm::IStreamObserver* observer) {
    const auto entered = state_->now();
    core::CancelSource cancel(request.cancel_token);
    request.cancel_token = cancel.token();
    request.stream = observer != nullptr;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (!state_->active.emplace(request.request_id, State::Active{cancel}).second)
            return Reply::failure({ErrorCode::InvalidArgument, "Inference request already active"});
    }
    struct Registration {
        State& state;
        const cm::ModelRequestId& id;
        ~Registration() { std::lock_guard<std::mutex> lock(state.mutex); state.active.erase(id); }
    } registration{*state_, request.request_id};
    std::vector<std::string> profiles{route.model_profile_id};
    profiles.insert(profiles.end(), route.fallback_profile_ids.begin(), route.fallback_profile_ids.end());
    std::set<std::string> tried;
    auto result = Reply::failure({ErrorCode::ResourceUnavailable, "No configured inference provider"});
    const auto input_limit = request.max_input_tokens, output_limit = request.sampling.max_output_tokens;
    for (const auto& id : profiles) {
        if (!tried.insert(id).second) continue;
        if (request.cancel_token.is_cancelled()) return Reply::failure({ErrorCode::Cancelled, "Inference cancelled"});
        if (request.deadline.is_expired(state_->now())) return Reply::failure({ErrorCode::Timeout, "Inference expired"});
        auto it = state_->providers.find(id);
        if (it == state_->providers.end() || !it->second) continue;
        const auto& caps = it->second->capabilities();
        request.model_profile_id = id;
        request.max_input_tokens = input_limit;
        request.sampling.max_output_tokens = output_limit;
        if (id == route.model_profile_id) {
            cap(request.max_input_tokens, route.max_input_tokens);
            cap(request.sampling.max_output_tokens, route.max_output_tokens);
        }
        cap(request.max_input_tokens, caps.context_window_tokens);
        cap(request.sampling.max_output_tokens, caps.max_output_tokens);
        bool may_retry = false;
        result = state_->attempt(request, *it->second, observer, entered, may_retry);
        if (!may_retry) break;
    }
    return result;
}

void InferenceService::request_cancel(const cm::ModelRequestId& id) noexcept {
    cm::IModelProvider* provider;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = state_->active.find(id);
        if (it == state_->active.end()) return;
        it->second.cancel.cancel();
        provider = it->second.provider;
    }
    if (provider) provider->request_cancel(id);
}
void InferenceService::reconcile_backend_stopped(const core::OperationId& op) noexcept {
    res::LeaseId id;
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto it = state_->charges.find(op);
        if (it == state_->charges.end()) return;
        if (!it->second.released) { it->second.acknowledged = true; return; }
        id = std::move(it->second.id);
        state_->charges.erase(it);
    }
    state_->resources->confirm_backend_stopped(id, op);
}
}  // namespace concrete::modules::model
