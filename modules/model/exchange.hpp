#pragma once

#include <concrete/contracts/model/provider.hpp>

#include <functional>
#include <map>
#include <mutex>

namespace concrete::modules::model::detail {
namespace cm = concrete::model;
using Reply = core::Result<cm::ModelResponse>;
using Clock = std::function<core::SteadyTimePoint()>;

inline constexpr char preflight_source[] = "model.preflight";
Reply reject(core::Error error);
std::optional<core::Error> preflight(const cm::ModelRequest&, const cm::InferenceCapabilities&, core::SteadyTimePoint);

class Exchange {
public:
    Exchange(const cm::ModelRequest&, const cm::InferenceCapabilities&, cm::IStreamObserver*,
             const Clock&, core::CancelToken);
    bool emit(const cm::TextDelta&);
    bool emit(const cm::ToolCallDelta&);
    bool running() const;
    Reply finish();

    cm::ModelResponse response;
    const core::CancelToken token;
private:
    const cm::ModelRequest& request_;
    cm::IStreamObserver* observer_;
    const Clock& now_;
    std::map<std::uint64_t, cm::ToolCallDelta> fragments_;
    std::uint64_t sequence_ = 0;
    void notify(cm::StreamEvent::Payload);
    bool assemble_calls();
};

class ActiveRequests {
public:
    Reply run(const cm::ModelRequest&, const cm::InferenceCapabilities&, cm::IStreamObserver*, const Clock&,
              const std::function<Reply(Exchange&)>&);
    void cancel(const cm::ModelRequestId&) noexcept;
private:
    std::mutex mutex_;
    std::map<cm::ModelRequestId, core::CancelSource> active_;
};
}  // namespace concrete::modules::model::detail
