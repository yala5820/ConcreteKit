#pragma once

#include <concrete/contracts/resource/manager.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace concrete::modules::resource {

struct WorkloadReservation {
    std::string pool_name;
    concrete::resource::WorkloadClass workload_class = concrete::resource::WorkloadClass::Vision;
    std::uint64_t reserved_bytes = 0;
};

struct FixedDeviceResourceManagerOptions {
    using WorkloadReservation = concrete::modules::resource::WorkloadReservation;

    std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now;
    std::function<core::SystemTimePoint()> system_now = std::chrono::system_clock::now;
    const concrete::resource::IResourceMonitor* host_monitor = nullptr;  // Borrowed for the manager lifetime.
    std::vector<WorkloadReservation> reservations{};
    std::uint64_t bytes_per_kv_token = 0;
};

// As required by ResourceLease, callers must return all handles before destroying the manager.
class FixedDeviceResourceManager final : public concrete::resource::IResourceManager,
                                         private concrete::resource::IResourceReleaser {
public:
    static core::Result<std::unique_ptr<FixedDeviceResourceManager>> create(
        concrete::resource::DeviceProfile profile, FixedDeviceResourceManagerOptions options = {});
    ~FixedDeviceResourceManager() override;

    const concrete::resource::DeviceProfile& device_profile() const noexcept override;
    core::Result<concrete::resource::AdmissionDecision> admit(const concrete::resource::ResourceRequest& request,
        std::shared_ptr<concrete::resource::IAdmissionObserver> observer = {}) override;
    void cancel_queued(const concrete::resource::WorkloadId& workload_id) noexcept override;
    void confirm_backend_stopped(const concrete::resource::LeaseId& lease_id,
                                 const core::OperationId& operation_id) noexcept override;
    void rollback_unused_lease(const concrete::resource::LeaseId& lease_id,
                               const core::OperationId& operation_id) noexcept override;
    concrete::resource::ResourceSnapshot snapshot() const override;
    void report_reclaimable_cache_bytes(std::string_view pool_name, std::uint64_t bytes) noexcept;
    void poll_timeouts() noexcept;
    void shutdown() noexcept;

private:
    struct State;
    FixedDeviceResourceManager(concrete::resource::DeviceProfile profile, FixedDeviceResourceManagerOptions options);
    void release_lease(const concrete::resource::LeaseId& lease_id, const core::OperationId& operation_id,
                       concrete::resource::LeaseReleaseKind kind) noexcept override;

    std::unique_ptr<State> state_;
};

}  // namespace concrete::modules::resource
