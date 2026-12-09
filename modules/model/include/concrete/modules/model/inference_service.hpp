#pragma once

#include <concrete/modules/model/model_fwd.hpp>
#include <concrete/contracts/model/provider.hpp>
#include <concrete/contracts/model/router.hpp>
#include <concrete/contracts/resource/manager.hpp>

#include <functional>
#include <map>
#include <memory>
#include <string_view>

namespace concrete::modules::model {
using InferenceResourceRequestBuilder = std::function<concrete::resource::ResourceRequest(
    const concrete::model::ModelRequest&, const concrete::model::InferenceCapabilities&)>;

// Custom providers can return this failure when no work reached the backend.
// It permits unused-lease rollback and fallback on resource unavailability.
core::Result<concrete::model::ModelResponse> reject_before_dispatch(core::Error error);

class InferenceService {
public:
    // Borrowed providers and manager outlive the service and all in-flight calls.
    // Admission is immediate. Supply a builder for product-specific pool selection
    // and memory estimates. The default uses a single configured physical pool.
    explicit InferenceService(std::map<std::string, concrete::model::IModelProvider*> providers,
        concrete::resource::IResourceManager* resources = nullptr, InferenceResourceRequestBuilder builder = {},
        std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now);
    ~InferenceService();
    const concrete::model::InferenceCapabilities* capabilities(std::string_view profile_id) const noexcept;
    core::Result<concrete::model::ModelResponse> infer(const concrete::model::ModelRequest&);
    core::Result<concrete::model::ModelResponse> infer_stream(const concrete::model::ModelRequest&,
                                                             concrete::model::IStreamObserver&);
    core::Result<concrete::model::ModelResponse> infer_routed(concrete::model::ModelRequest,
        const concrete::model::RouteDecision&, concrete::model::IStreamObserver* observer = nullptr);
    void request_cancel(const concrete::model::ModelRequestId&) noexcept;
    void reconcile_backend_stopped(const core::OperationId&) noexcept;
private:
    struct State;
    std::unique_ptr<State> state_;
};
}  // namespace concrete::modules::model
