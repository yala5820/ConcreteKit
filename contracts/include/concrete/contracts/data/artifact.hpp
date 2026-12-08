#pragma once

#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/time.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace concrete::data {

enum class DataMemoryDomain { HostMemory, SharedMemory, GpuDevice, NpuDevice, ExternalHandle };
enum class BackpressurePolicy { DropNewest, DropOldest, BlockBounded, Reject };
enum class SyncState { Pending, Ready, Failed, Expired };

struct BufferMetadata {
    std::string format;
    std::vector<std::uint64_t> dimensions;
    std::vector<std::uint64_t> strides_bytes;
    std::uint64_t size_bytes = 0;
    std::optional<std::string> coordinate_frame;
    std::string source_device_id;
    std::optional<std::uint64_t> frame_sequence;
    core::SystemTimePoint captured_at{};
    core::SteadyTimePoint expires_at = core::SteadyTimePoint::min();  // Exclusive upper bound.
};

// Owning control-plane metadata. The store resolves the ID in the requesting
// task's authorization scope before pinning or mapping any data-plane buffer.
struct ArtifactRef {
    core::ArtifactId artifact_id;
    std::string media_type;
    DataMemoryDomain memory_domain = DataMemoryDomain::ExternalHandle;
    BufferMetadata metadata;
    BackpressurePolicy backpressure = BackpressurePolicy::Reject;
    bool allow_cloud_upload = false;
    bool requires_redaction = false;
    std::optional<std::string> external_handle_id;
};

}  // namespace concrete::data
