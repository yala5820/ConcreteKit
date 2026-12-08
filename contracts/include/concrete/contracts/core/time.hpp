#pragma once

#include <chrono>
#include <optional>

namespace concrete::core {

using SteadyTimePoint = std::chrono::steady_clock::time_point;
using SystemTimePoint = std::chrono::system_clock::time_point;
using Duration = std::chrono::steady_clock::duration;

class Deadline {
public:
    constexpr Deadline() = default;
    static constexpr Deadline none() noexcept { return {}; }
    static constexpr Deadline at(SteadyTimePoint when) noexcept { return Deadline{when}; }

    static constexpr Deadline after(Duration delay,
                                    SteadyTimePoint now = std::chrono::steady_clock::now()) noexcept {
        if (delay <= Duration::zero()) return at(now);
        if (now > SteadyTimePoint::max() - delay) return at(SteadyTimePoint::max());
        return at(now + delay);
    }

    constexpr bool is_expired(SteadyTimePoint now) const noexcept {
        return when_ && now >= *when_;
    }

    // An absent duration means unlimited. Elapsed deadlines have zero remaining.
    constexpr std::optional<Duration> remaining(SteadyTimePoint now) const noexcept {
        if (!when_) return std::nullopt;
        if (now >= *when_) return Duration::zero();
        if (now < SteadyTimePoint{} && *when_ > SteadyTimePoint::max() + now.time_since_epoch()) {
            return Duration::max();
        }
        return *when_ - now;
    }

private:
    explicit constexpr Deadline(SteadyTimePoint when) : when_(when) {}
    std::optional<SteadyTimePoint> when_;
};

}  // namespace concrete::core
