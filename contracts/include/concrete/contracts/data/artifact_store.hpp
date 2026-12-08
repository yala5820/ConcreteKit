#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/data/buffer.hpp>

namespace concrete::data {

class IArtifactStore {
public:
    virtual ~IArtifactStore() = default;
    virtual core::Result<ArtifactRef> describe(const core::ArtifactId& artifact_id, const core::TaskId& task_id) const = 0;
    // Check current task authorization and deadline on every acquisition.
    virtual core::Result<BufferLease> acquire_read_lease(const core::ArtifactId& artifact_id,
                                                         const core::TaskId& task_id, core::Deadline deadline) = 0;
};

}  // namespace concrete::data
