#pragma once

#include <concrete/contracts/resource/lease.hpp>
#include <concrete/contracts/resource/monitor.hpp>

#include <memory>

namespace concrete::resource {

class IAdmissionObserver {
public:
    virtual ~IAdmissionObserver() = default;
    virtual void on_admission(const WorkloadId& workload_id, AdmissionDecision decision) noexcept = 0;
};

class IResourceManager {
public:
    virtual ~IResourceManager() = default;
    virtual const DeviceProfile& device_profile() const noexcept = 0;
    // Resolve aliases before accounting. Queue only with an observer, retaining it
    // through one final Granted or Rejected notification outside manager locks.
    // Recheck capacity, deadline and cancellation before granting a queued request.
    virtual core::Result<AdmissionDecision> admit(const ResourceRequest& request,
        std::shared_ptr<IAdmissionObserver> observer = {}) = 0;
    // If still queued, reject via its observer. Repeated cancellation is harmless.
    virtual void cancel_queued(const WorkloadId& workload_id) noexcept = 0;
    // Reconcile only a matching unconfirmed charge. Duplicate or stale evidence is harmless.
    virtual void confirm_backend_stopped(const LeaseId& lease_id, const core::OperationId& operation_id) noexcept = 0;
    // Roll back a matching reservation known never to have been dispatched, at most once.
    virtual void rollback_unused_lease(const LeaseId& lease_id, const core::OperationId& operation_id) noexcept = 0;
    virtual ResourceSnapshot snapshot() const = 0;
};

}  // namespace concrete::resource
