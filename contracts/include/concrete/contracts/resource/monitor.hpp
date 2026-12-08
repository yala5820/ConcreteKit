#pragma once

#include <concrete/contracts/resource/device_profile.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace concrete::resource {

struct PoolUsageSnapshot {
    PhysicalPoolId pool_id;
    std::uint64_t budget_bytes = 0;
    std::uint64_t safety_headroom_bytes = 0;
    std::uint64_t allocated_bytes = 0;    // Includes unconfirmed physical occupancy.
    std::uint64_t unconfirmed_bytes = 0;
    // Space reusable inside the backend pool. Physical return to other modules
    // requires a separately confirmed shrink or deallocation.
    std::uint64_t reclaimable_cache_bytes = 0;
    std::size_t active_leases = 0;
    std::size_t queued_requests = 0;
};

struct ResourceSnapshot {
    core::SystemTimePoint captured_at{};
    std::vector<PoolUsageSnapshot> pools;  // One entry per physical pool.
    std::optional<bool> thermal_throttled;
    std::optional<std::uint64_t> host_available_memory_bytes;
};

class IResourceMonitor {
public:
    virtual ~IResourceMonitor() = default;
    virtual core::Result<ResourceSnapshot> sample() const = 0;
};

}  // namespace concrete::resource
