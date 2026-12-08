#pragma once

#include <concrete/contracts/core/cancel.hpp>
#include <concrete/contracts/resource/device_profile.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace concrete::resource {

using LeaseId = core::Id<struct LeaseTag>;
using WorkloadId = core::Id<struct WorkloadTag>;

enum class Interruptibility { NonInterruptible, CooperativeCancel, Chunked, Preemptible };
enum class AdmissionStatus { Granted, Queued, Rejected };

struct ResourceRequest {
    WorkloadId workload_id;
    core::TaskId task_id;
    core::OperationId operation_id;
    std::string pool_name;
    WorkloadClass workload_class = WorkloadClass::Background;
    core::TaskPriority priority = core::TaskPriority::Normal;
    core::Deadline deadline;
    core::CancelToken cancel_token;
    std::uint64_t incremental_memory_bytes = 0;  // New persistent bytes for this workload.
    std::uint64_t workspace_peak_bytes = 0;      // Additional transient peak.
    std::uint64_t kv_tokens_requested = 0;
    std::uint64_t max_output_tokens = 0;
    std::size_t concurrency_slots = 1;
    Interruptibility interruptibility = Interruptibility::NonInterruptible;
};

enum class LeaseReleaseKind { Unconfirmed, BackendStoppedConfirmed, UnusedRollback };

class IResourceReleaser {
public:
    virtual ~IResourceReleaser() = default;
    // Unconfirmed relinquishes the handle but keeps capacity charged to the pair.
    // UnusedRollback requires proof that the reserved work was never dispatched.
    virtual void release_lease(const LeaseId& lease_id, const core::OperationId& operation_id,
                               LeaseReleaseKind kind) noexcept = 0;
};

// One owner. The issuing manager/releaser must outlive every outstanding lease.
class ResourceLease {
public:
    ResourceLease() = default;
    ResourceLease(LeaseId id, core::OperationId operation, PhysicalPoolId pool, std::uint64_t bytes, std::size_t slots,
                  IResourceReleaser& releaser) noexcept
        : lease_id_(std::move(id)), operation_id_(std::move(operation)), pool_id_(std::move(pool)),
          bytes_(bytes), slots_(slots), releaser_(&releaser) {}
    ~ResourceLease() { release(); }
    ResourceLease(const ResourceLease&) = delete;
    ResourceLease& operator=(const ResourceLease&) = delete;
    ResourceLease(ResourceLease&& other) noexcept { *this = std::move(other); }
    ResourceLease& operator=(ResourceLease&& other) noexcept {
        if (this != &other) {
            release();
            lease_id_ = std::move(other.lease_id_);
            operation_id_ = std::move(other.operation_id_);
            pool_id_ = std::move(other.pool_id_);
            bytes_ = std::exchange(other.bytes_, 0);
            slots_ = std::exchange(other.slots_, 0);
            stopped_ = std::exchange(other.stopped_, false);
            releaser_ = std::exchange(other.releaser_, nullptr);
        }
        return *this;
    }

    const LeaseId& lease_id() const & noexcept { return lease_id_; }
    const LeaseId& lease_id() const && = delete;
    const core::OperationId& operation_id() const & noexcept { return operation_id_; }
    const core::OperationId& operation_id() const && = delete;
    const PhysicalPoolId& pool_id() const & noexcept { return pool_id_; }
    const PhysicalPoolId& pool_id() const && = delete;
    std::uint64_t granted_memory_bytes() const noexcept { return bytes_; }
    std::size_t granted_slots() const noexcept { return slots_; }
    bool is_active() const noexcept { return releaser_ != nullptr; }
    // Mark a backend acknowledgement for the next release or destruction.
    void confirm_backend_stopped() noexcept { stopped_ = true; }
    void release() noexcept {
        release_as(stopped_ ? LeaseReleaseKind::BackendStoppedConfirmed : LeaseReleaseKind::Unconfirmed);
    }
    // Only the owner that knows no dispatch occurred may roll back the reservation.
    void release_unused() noexcept {
        release_as(LeaseReleaseKind::UnusedRollback);
    }

private:
    void release_as(LeaseReleaseKind kind) noexcept {
        if (auto* owner = std::exchange(releaser_, nullptr)) owner->release_lease(lease_id_, operation_id_, kind);
    }
    LeaseId lease_id_;
    core::OperationId operation_id_;
    PhysicalPoolId pool_id_;
    std::uint64_t bytes_ = 0;
    std::size_t slots_ = 0;
    bool stopped_ = false;
    IResourceReleaser* releaser_ = nullptr;
};

struct AdmissionDecision {
    AdmissionStatus status = AdmissionStatus::Rejected;
    std::optional<ResourceLease> lease;         // Granted only.
    std::optional<std::size_t> queue_position;  // Queued only, zero is the front.
    std::optional<core::Error> rejection_error;
};

}  // namespace concrete::resource
