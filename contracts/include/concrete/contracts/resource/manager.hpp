#pragma once

#include <concrete/contracts/resource/lease.hpp>
#include <concrete/contracts/resource/monitor.hpp>

namespace concrete::resource {

class IResourceManager {
public:
    virtual ~IResourceManager() = default;
    virtual const DeviceProfile& device_profile() const noexcept = 0;
    // Resolve aliases before accounting. Queued requests hold no grant and
    // require fresh capacity, deadline and cancellation checks before dispatch.
    virtual core::Result<AdmissionDecision> admit(const ResourceRequest& request) = 0;
    virtual ResourceSnapshot snapshot() const = 0;
};

}  // namespace concrete::resource
