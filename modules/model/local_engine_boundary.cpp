#include <concrete/modules/model/local_engine_boundary.hpp>
#include "exchange.hpp"

namespace concrete::modules::model {
namespace cm = concrete::model;
using detail::Reply;

LocalEngineModelProvider::LocalEngineModelProvider(LocalEngineConfig config, ILocalEngineAdapter& adapter)
    : config_(std::move(config)), adapter_(adapter), active_(std::make_unique<detail::ActiveRequests>()) {
    if (!config_.now) config_.now = std::chrono::steady_clock::now;
}
LocalEngineModelProvider::~LocalEngineModelProvider() = default;
const cm::InferenceCapabilities& LocalEngineModelProvider::capabilities() const noexcept { return config_.capabilities; }
Reply LocalEngineModelProvider::infer(const cm::ModelRequest& request) { return run(request, nullptr); }
Reply LocalEngineModelProvider::infer_stream(const cm::ModelRequest& request, cm::IStreamObserver& observer) {
    return run(request, &observer);
}
void LocalEngineModelProvider::request_cancel(const cm::ModelRequestId& id) noexcept {
    active_->cancel(id);
    adapter_.request_cancel(id);
}
Reply LocalEngineModelProvider::run(const cm::ModelRequest& request, cm::IStreamObserver* observer) {
    return active_->run(request, capabilities(), observer, config_.now, [&](detail::Exchange& exchange) {
        auto input = request;
        input.stream = observer != nullptr;
        input.cancel_token = exchange.token;
        auto outcome = adapter_.generate(input, [&](const ILocalEngineAdapter::Delta& delta) {
            return std::visit([&](const auto& item) { return exchange.emit(item); }, delta);
        });
        exchange.response.finish_reason = outcome.finish_reason;
        exchange.response.error = std::move(outcome.error);
        exchange.response.metrics = outcome.metrics;
        exchange.response.backend_stopped_confirmed = outcome.backend_stopped_confirmed;
        return exchange.finish();
    });
}

bool llama_cpp_support_enabled() noexcept { return CONCRETE_LLAMA_CPP_ENABLED != 0; }

core::Result<std::unique_ptr<cm::IModelProvider>> create_llama_cpp_provider(const LocalEngineConfig& config) {
    using Result = core::Result<std::unique_ptr<cm::IModelProvider>>;
    if (!llama_cpp_support_enabled()) return Result::failure({core::ErrorCode::ResourceUnavailable, "llama.cpp disabled"});
    if (!config.adapter) return Result::failure({core::ErrorCode::ResourceUnavailable, "Missing llama.cpp adapter"});
    return Result::success(std::make_unique<LocalEngineModelProvider>(config, *config.adapter));
}
}  // namespace concrete::modules::model
