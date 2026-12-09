#pragma once

#include <concrete/contracts/model/provider.hpp>
#include <concrete/modules/model/http_client.hpp>

#include <functional>
#include <memory>

namespace concrete::modules::model {

struct OpenAiHttpProviderConfig {
    std::string endpoint_url;
    std::string api_key;
    std::string model_name;
    concrete::model::InferenceCapabilities capabilities;
    std::vector<HttpHeader> extra_headers;
    // Opt in for endpoints honoring the public scope/namespace pair. Deploy
    // private requests on a transport with isolated or cold cache defaults.
    bool emit_cache_hint_headers = false;
    std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now;
};

class OpenAiHttpModelProvider final : public concrete::model::IModelProvider {
public:
    static core::Result<std::unique_ptr<OpenAiHttpModelProvider>> create(OpenAiHttpProviderConfig, IHttpClient&);
    ~OpenAiHttpModelProvider() override;
    const concrete::model::InferenceCapabilities& capabilities() const noexcept override;
    core::Result<concrete::model::ModelResponse> infer(const concrete::model::ModelRequest&) override;
    core::Result<concrete::model::ModelResponse> infer_stream(const concrete::model::ModelRequest&,
                                                             concrete::model::IStreamObserver&) override;
    void request_cancel(const concrete::model::ModelRequestId&) noexcept override;

private:
    OpenAiHttpModelProvider(OpenAiHttpProviderConfig, IHttpClient&);
    core::Result<concrete::model::ModelResponse> run(const concrete::model::ModelRequest&,
                                                    concrete::model::IStreamObserver*);
    OpenAiHttpProviderConfig config_;
    IHttpClient& client_;
    std::unique_ptr<detail::ActiveRequests> active_;
};
}  // namespace concrete::modules::model
