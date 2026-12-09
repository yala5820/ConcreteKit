#pragma once

#include <concrete/modules/model/model_fwd.hpp>
#include <concrete/contracts/model/provider.hpp>

#include <functional>
#include <memory>
#include <mutex>

namespace concrete::modules::model {

struct ReplayTurn {
    std::vector<std::variant<concrete::model::TextDelta, concrete::model::ToolCallDelta>> deltas;
    concrete::model::FinishReason finish_reason = concrete::model::FinishReason::Stop;
    concrete::model::InferenceMetrics metrics;
    bool backend_stopped_confirmed = false;
    std::optional<core::Error> preflight_error;
    std::optional<core::Error> stream_error;
    bool truncated = false;
};

class ReplayModelProvider final : public concrete::model::IModelProvider {
public:
    using Handler = std::function<ReplayTurn(const concrete::model::ModelRequest&)>;
    using Clock = std::function<core::SteadyTimePoint()>;
    ReplayModelProvider(concrete::model::InferenceCapabilities, std::vector<ReplayTurn>,
                        Clock now = std::chrono::steady_clock::now);
    ReplayModelProvider(concrete::model::InferenceCapabilities, Handler, Clock now = std::chrono::steady_clock::now);
    ~ReplayModelProvider() override;
    std::vector<concrete::model::ModelRequest> requests() const;
    const concrete::model::InferenceCapabilities& capabilities() const noexcept override;
    core::Result<concrete::model::ModelResponse> infer(const concrete::model::ModelRequest&) override;
    core::Result<concrete::model::ModelResponse> infer_stream(const concrete::model::ModelRequest&,
                                                             concrete::model::IStreamObserver&) override;
    void request_cancel(const concrete::model::ModelRequestId&) noexcept override;

private:
    core::Result<concrete::model::ModelResponse> run(const concrete::model::ModelRequest&,
                                                    concrete::model::IStreamObserver*);
    concrete::model::InferenceCapabilities caps_;
    std::vector<ReplayTurn> turns_;
    Handler handler_;
    Clock now_;
    std::unique_ptr<detail::ActiveRequests> active_;
    mutable std::mutex mutex_;
    std::vector<concrete::model::ModelRequest> requests_;
    std::size_t next_ = 0;
};
}  // namespace concrete::modules::model
