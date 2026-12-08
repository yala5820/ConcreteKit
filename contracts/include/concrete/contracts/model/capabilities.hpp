#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace concrete::model {

enum class CapabilitySupport { Unknown, Unsupported, Supported };

constexpr bool is_supported(CapabilitySupport support) noexcept {
    return support == CapabilitySupport::Supported;
}

constexpr bool is_known(CapabilitySupport support) noexcept {
    return support == CapabilitySupport::Supported || support == CapabilitySupport::Unsupported;
}

enum class DeploymentLocation { Unknown, OnDevice, LocalServer, Cloud };
enum class CancelGranularity { Unknown, None, RequestBoundary, ChunkBoundary, TokenBoundary };

struct StructuredOutputCapabilities {
    CapabilitySupport native_tool_calling = CapabilitySupport::Unknown;
    CapabilitySupport parallel_tool_calling = CapabilitySupport::Unknown;
    CapabilitySupport json_object = CapabilitySupport::Unknown;
    CapabilitySupport json_schema_subset = CapabilitySupport::Unknown;
    CapabilitySupport sampling_grammar = CapabilitySupport::Unknown;
};

struct CacheCapabilities {
    CapabilitySupport prefix_reuse = CapabilitySupport::Unknown;
    CapabilitySupport session_affinity = CapabilitySupport::Unknown;
    CapabilitySupport physical_prefix_sharing = CapabilitySupport::Unknown;
    CapabilitySupport cache_retention_hints = CapabilitySupport::Unknown;
    CapabilitySupport cache_offload = CapabilitySupport::Unknown;
    CapabilitySupport cache_pool_resize = CapabilitySupport::Unknown;
};

// Capabilities describe this deployed model/backend pair. Absent capacities
// have not been measured for this configuration.
struct InferenceCapabilities {
    std::string model_id;
    std::string backend_name;
    DeploymentLocation location = DeploymentLocation::Unknown;
    std::optional<std::uint64_t> context_window_tokens;
    std::optional<std::uint64_t> max_output_tokens;
    std::optional<std::uint64_t> max_concurrency;
    std::optional<std::uint64_t> resident_memory_bytes;
    std::optional<std::uint64_t> peak_workspace_bytes;
    CapabilitySupport streaming = CapabilitySupport::Unknown;
    CapabilitySupport vision_input = CapabilitySupport::Unknown;
    CapabilitySupport audio_input = CapabilitySupport::Unknown;
    CancelGranularity cancel_granularity = CancelGranularity::Unknown;
    StructuredOutputCapabilities structured_output;
    CacheCapabilities cache;
};

}  // namespace concrete::model
