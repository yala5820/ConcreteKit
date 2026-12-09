#include "exchange.hpp"
#include "json.hpp"

#include <set>

namespace concrete::modules::model::detail {
using core::Error;
using core::ErrorCode;
using cm::FinishReason;

Reply reject(Error error) {
    error.source = preflight_source;
    return Reply::failure(std::move(error));
}

std::optional<Error> preflight(const cm::ModelRequest& request, const cm::InferenceCapabilities& caps,
                               core::SteadyTimePoint now) {
    if (caps.location == cm::DeploymentLocation::Cloud && !request.allow_cloud_upload)
        return Error{ErrorCode::PermissionDenied, "Cloud upload is not authorized"};
    if (request.output_constraint.required &&
        !cm::is_supported(request.output_constraint.mode_support(caps.structured_output)))
        return Error{ErrorCode::InvalidArgument, "Required output constraint unavailable"};
    if (request.request_id.value.empty() || request.messages.empty())
        return Error{ErrorCode::InvalidArgument, "Inference requires a request ID and messages"};
    if (request.cancel_token.is_cancelled()) return Error{ErrorCode::Cancelled, "Inference cancelled before dispatch"};
    if (request.deadline.is_expired(now)) return Error{ErrorCode::Timeout, "Inference deadline elapsed"};
    return {};
}

Exchange::Exchange(const cm::ModelRequest& request, const cm::InferenceCapabilities& caps,
                   cm::IStreamObserver* observer, const Clock& now, core::CancelToken cancel)
    : response(cm::ModelResponse::for_request(request)), token(std::move(cancel)),
      request_(request), observer_(observer), now_(now) {
    response.model_id = caps.model_id;
}

bool Exchange::running() const {
    return !response.error && !token.is_cancelled() && !request_.deadline.is_expired(now_());
}

void Exchange::notify(cm::StreamEvent::Payload payload) {
    if (observer_) observer_->on_event({request_.request_id, sequence_++, std::move(payload)});
}

bool Exchange::emit(const cm::TextDelta& delta) {
    if (!running()) return false;
    response.text += delta.text;
    if (observer_) notify(delta);
    return running();
}

bool Exchange::emit(const cm::ToolCallDelta& delta) {
    if (!running()) return false;
    auto& call = fragments_[delta.call_index];
    call.call_id_fragment += delta.call_id_fragment;
    call.tool_id_fragment += delta.tool_id_fragment;
    call.arguments_fragment += delta.arguments_fragment;
    if (observer_) notify(delta);
    return running();
}

bool Exchange::assemble_calls() {
    std::set<std::string> ids;
    std::vector<cm::ModelToolCall> calls;
    for (auto& entry : fragments_) {
        auto& call = entry.second;
        auto args = parse_json(call.arguments_fragment);
        if (call.call_id_fragment.empty() || call.tool_id_fragment.empty() ||
            !ids.insert(call.call_id_fragment).second || !args.ok() ||
            !args.value().get_if<core::Value::Object>()) return false;
        calls.push_back({std::move(call.call_id_fragment), std::move(call.tool_id_fragment),
                         std::move(args).value(), std::move(call.arguments_fragment)});
    }
    if (response.finish_reason == FinishReason::ToolCalls && calls.empty()) return false;
    if (response.finish_reason == FinishReason::ToolCalls || response.finish_reason == FinishReason::Stop)
        response.tool_calls = std::move(calls);
    return true;
}

Reply Exchange::finish() {
    auto& reason = response.finish_reason;
    auto cancellation = request_.cancel_token.reason();
    if (!cancellation) cancellation = token.reason();
    if (cancellation || reason == FinishReason::Cancelled) {
        response.error = Error{ErrorCode::Cancelled, "Inference cancelled"};
    } else if (request_.deadline.is_expired(now_()) || reason == FinishReason::TimedOut) {
        response.error = Error{ErrorCode::Timeout, "Inference deadline elapsed"};
    } else if (!response.error) {
        if (reason == FinishReason::ContentFiltered)
            response.error = Error{ErrorCode::GuardRejected, "Output filtered by backend"};
        else if (reason == FinishReason::Error || reason == FinishReason::Unknown || !assemble_calls())
            response.error = Error{ErrorCode::BackendError, "Missing finish reason or invalid model output"};
    }
    if (response.error) {
        response.tool_calls.clear();
        const auto code = response.error->code;
        if (code == ErrorCode::Cancelled) {
            reason = FinishReason::Cancelled;
            notify(cm::StreamCancelled{cancellation.value_or(core::CancelReason::UserRequested),
                                       response.metrics, response.backend_stopped_confirmed});
        } else {
            if (code == ErrorCode::Timeout) reason = FinishReason::TimedOut;
            else if (reason != FinishReason::ContentFiltered) reason = FinishReason::Error;
            notify(cm::StreamFailed{*response.error, response.metrics, response.backend_stopped_confirmed});
        }
    } else if (observer_) notify(cm::StreamCompleted{response});
    return Reply::success(std::move(response));
}

Reply ActiveRequests::run(const cm::ModelRequest& request, const cm::InferenceCapabilities& caps,
                          cm::IStreamObserver* observer, const Clock& now,
                          const std::function<Reply(Exchange&)>& invoke) {
    if (auto error = preflight(request, caps, now())) return reject(*error);
    core::CancelSource source(request.cancel_token);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_.emplace(request.request_id, source).second)
            return reject({ErrorCode::InvalidArgument, "Request ID already active"});
    }
    struct Registration {
        ActiveRequests& owner;
        const cm::ModelRequestId& id;
        ~Registration() {
            std::lock_guard<std::mutex> lock(owner.mutex_);
            owner.active_.erase(id);
        }
    } registration{*this, request.request_id};
    Exchange exchange(request, caps, observer, now, source.token());
    return invoke(exchange);
}

void ActiveRequests::cancel(const cm::ModelRequestId& id) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_.find(id);
    if (it != active_.end()) it->second.cancel();
}
}  // namespace concrete::modules::model::detail
