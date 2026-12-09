#pragma once

#include <concrete/contracts/resource/device_profile.hpp>

#include <array>
#include <cstddef>

namespace concrete::modules::resource::detail {

constexpr auto workload_count = static_cast<std::size_t>(concrete::resource::WorkloadClass::Background) + 1;
inline std::size_t index(concrete::resource::WorkloadClass workload) noexcept {
    return static_cast<std::size_t>(workload);
}

inline core::Result<void> validate_profile(const concrete::resource::DeviceProfile& profile) {
    auto valid = profile.validate();
    if (!valid.ok()) return valid;
    if (profile.max_inference_concurrency == 0) {
        return core::Result<void>::failure({core::ErrorCode::InvalidArgument, "Zero inference concurrency"});
    }
    std::array<bool, workload_count> placed{};
    for (const auto& placement : profile.placements) {
        const auto i = index(placement.workload_class);
        if (i >= placed.size() || placed[i] || placement.max_concurrency == 0) {
            return core::Result<void>::failure({core::ErrorCode::InvalidArgument, "Invalid or duplicate compute placement"});
        }
        placed[i] = true;
    }
    return core::Result<void>::success();
}

}  // namespace concrete::modules::resource::detail
