#pragma once

#include <concrete/modules/model/model_fwd.hpp>
#include <concrete/contracts/model/provider.hpp>

#include <functional>
#include <memory>

namespace concrete::modules::model {

struct LocalEngineOutcome {
    concrete::model::FinishReason finish_reason = concrete::model::FinishReason::Unknown;
    concrete::model::InferenceMetrics metrics;
    std::optional<core::Error> error;
    bool backend_stopped_confirmed = false;
};

class ILocalEngineAdapter {
public:
    using Delta = std::variant<concrete::model::TextDelta, concrete::model::ToolCallDelta>;
    using Emit = std::function<bool(const Delta&)>;
    virtual ~ILocalEngineAdapter() = default;
    // Emit synchronously for both entry points. Stop generating when emit returns false.
    virtual LocalEngineOutcome generate(const concrete::model::ModelRequest&, const Emit& emit) = 0;
    virtual void request_cancel(const concrete::model::ModelRequestId&) noexcept = 0;
};

struct LocalEngineConfig {
    concrete::model::InferenceCapabilities capabilities;
    std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now;
    ILocalEngineAdapter* adapter = nullptr;  // Borrowed host llama.cpp binding for the opt-in factory.
};

class LocalEngineModelProvider final : public concrete::model::IModelProvider {
public:
    LocalEngineModelProvider(LocalEngineConfig, ILocalEngineAdapter&);
    ~LocalEngineModelProvider() override;
    const concrete::model::InferenceCapabilities& capabilities() const noexcept override;
    core::Result<concrete::model::ModelResponse> infer(const concrete::model::ModelRequest&) override;
    core::Result<concrete::model::ModelResponse> infer_stream(const concrete::model::ModelRequest&,
                                                             concrete::model::IStreamObserver&) override;
    void request_cancel(const concrete::model::ModelRequestId&) noexcept override;
private:
    core::Result<concrete::model::ModelResponse> run(const concrete::model::ModelRequest&,
                                                    concrete::model::IStreamObserver*);
    LocalEngineConfig config_;
    ILocalEngineAdapter& adapter_;
    std::unique_ptr<detail::ActiveRequests> active_;
};

bool llama_cpp_support_enabled() noexcept;
core::Result<std::unique_ptr<concrete::model::IModelProvider>> create_llama_cpp_provider(const LocalEngineConfig&);
}  // namespace concrete::modules::model
