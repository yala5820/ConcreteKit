#include <concrete/modules/model/replay_model_provider.hpp>
#include "exchange.hpp"

namespace concrete::modules::model {
namespace cm = concrete::model;
using detail::Reply;

ReplayModelProvider::ReplayModelProvider(cm::InferenceCapabilities caps, std::vector<ReplayTurn> turns, Clock now)
    : caps_(std::move(caps)), turns_(std::move(turns)), now_(now ? std::move(now) : std::chrono::steady_clock::now),
      active_(std::make_unique<detail::ActiveRequests>()) {}

ReplayModelProvider::ReplayModelProvider(cm::InferenceCapabilities caps, Handler handler, Clock now)
    : ReplayModelProvider(std::move(caps), std::vector<ReplayTurn>{}, std::move(now)) { handler_ = std::move(handler); }

ReplayModelProvider::~ReplayModelProvider() = default;
const cm::InferenceCapabilities& ReplayModelProvider::capabilities() const noexcept { return caps_; }
std::vector<cm::ModelRequest> ReplayModelProvider::requests() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
}
Reply ReplayModelProvider::infer(const cm::ModelRequest& request) { return run(request, nullptr); }
Reply ReplayModelProvider::infer_stream(const cm::ModelRequest& request, cm::IStreamObserver& observer) {
    return run(request, &observer);
}
void ReplayModelProvider::request_cancel(const cm::ModelRequestId& id) noexcept { active_->cancel(id); }

Reply ReplayModelProvider::run(const cm::ModelRequest& request, cm::IStreamObserver* observer) {
    bool recorded = false;
    auto result = active_->run(request, caps_, observer, now_, [&](detail::Exchange& exchange) {
        ReplayTurn turn;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            requests_.push_back(request);
            recorded = true;
            if (!handler_) {
                if (next_ == turns_.size())
                    return detail::reject({core::ErrorCode::ResourceUnavailable, "Replay exhausted"});
                turn = std::move(turns_[next_++]);
            }
        }
        if (handler_) {
            auto input = request;
            input.stream = observer != nullptr;
            input.cancel_token = exchange.token;
            turn = handler_(input);
        }
        if (turn.preflight_error) return detail::reject(*turn.preflight_error);
        for (const auto& delta : turn.deltas) {
            if (!std::visit([&](const auto& item) { return exchange.emit(item); }, delta)) break;
        }
        exchange.response.metrics = turn.metrics;
        exchange.response.backend_stopped_confirmed = turn.backend_stopped_confirmed;
        exchange.response.finish_reason = turn.finish_reason;
        exchange.response.error = turn.stream_error;
        if (turn.truncated) exchange.response.error = core::Error{core::ErrorCode::BackendError, "Replay truncated"};
        return exchange.finish();
    });
    if (!recorded) {
        // Record shared preflight rejections without consuming a scripted turn.
        std::lock_guard<std::mutex> lock(mutex_);
        requests_.push_back(request);
    }
    return result;
}
}  // namespace concrete::modules::model
