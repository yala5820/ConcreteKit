#pragma once

#include <concrete/contracts/context/memory_store.hpp>
#include <concrete/contracts/context/state_provider.hpp>
#include <concrete/contracts/core/task.hpp>
#include <concrete/contracts/model/capabilities.hpp>
#include <concrete/contracts/model/types.hpp>
#include <concrete/contracts/session/session_event.hpp>
#include <concrete/contracts/tool/snapshot.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace concrete::context {

struct ContextBuildRequest {
    core::TaskSnapshot task;
    model::InferenceCapabilities capabilities{};
    tool::ToolSnapshot tools{};
    model::DeploymentLocation location = model::DeploymentLocation::Unknown;
    std::optional<std::uint64_t> max_input_tokens{};
    bool allow_cloud_upload = false;
    std::optional<model::CacheHint> cache_hint{};
    std::vector<session::SessionEvent> session_events{};
    std::optional<EnvironmentStateSnapshot> environment_state{};
    std::vector<MemoryRecord> memory_records{};
    std::string inference_purpose{};
    model::OutputConstraint output_constraint{};
    core::Value context_requirements{};  // From the accepted InferProposal.
};

struct ContextBuildResult {
    std::vector<model::Message> messages;
    model::ModelToolSet tools;
    std::optional<model::CacheHint> cache_hint;
    std::optional<std::uint64_t> estimated_input_tokens;
    std::size_t stable_prefix_message_count = 0;  // Leading stable messages, bounded by messages.size().
    std::size_t dropped_history_events = 0;
};

class IContextBuilder {
public:
    virtual ~IContextBuilder() = default;
    // Project authorized inputs within the token budget. Preserve tool
    // bindings and history order. Put changing facts after the stable prefix.
    // Never widen cache scope or export private inputs for a cache hit.
    virtual core::Result<ContextBuildResult> build(const ContextBuildRequest& request) = 0;
};

}  // namespace concrete::context
