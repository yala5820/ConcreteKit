#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/model/capabilities.hpp>
#include <concrete/contracts/model/stream.hpp>

namespace concrete::model {

class IStreamObserver {
public:
    virtual ~IStreamObserver() = default;
    // Borrowed for this callback. Copy an event to retain it.
    virtual void on_event(const StreamEvent& event) = 0;
};

class IModelProvider {
public:
    virtual ~IModelProvider() = default;
    // Immutable for the provider's lifetime.
    virtual const InferenceCapabilities& capabilities() const noexcept = 0;

    // Both entry points check upload permission before sending data to the cloud
    // and reject a required constraint they cannot enforce. Honor deadline and
    // cancel_token at the backend's advertised granularity.
    // A received outcome carries finish_reason, metrics and stop confirmation.
    // Use Result::failure when there is no model response (e.g. preflight rejection).
    virtual core::Result<ModelResponse> infer(const ModelRequest& request) = 0;

    // Callbacks are serialized per request and finish before return. Once a
    // stream starts, emit exactly one terminal event. Rejection before start
    // may return an error without events. StreamCompleted mirrors the returned
    // response. Failure/cancellation retain available metrics and stop evidence.
    virtual core::Result<ModelResponse> infer_stream(const ModelRequest& request, IStreamObserver& observer) = 0;

    // Idempotent signal, safe during inference and from an observer callback.
    // Release backend resources only on explicit backend_stopped_confirmed
    // evidence in the response or terminal event.
    virtual void request_cancel(const ModelRequestId& request_id) noexcept = 0;
};

}  // namespace concrete::model
