#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/task.hpp>
#include <concrete/contracts/model/capabilities.hpp>
#include <concrete/contracts/model/output_constraint.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace concrete::model {

enum class ResourcePressure { Unknown, Normal, Elevated, Critical };

struct RoutingContext {
    core::TaskId task_id;
    core::GoalRevision goal_revision;
    core::TaskPriority priority = core::TaskPriority::Normal;
    core::ExecutionMode mode = core::ExecutionMode::Loop;
    core::Deadline deadline;
    std::optional<std::uint64_t> estimated_input_tokens;
    OutputConstraint output_constraint;
    bool requires_tools = false;
    bool requires_vision = false;
    bool allow_cloud_upload = false;
    bool network_available = false;
    ResourcePressure resource_pressure = ResourcePressure::Unknown;

    // Permission and connectivity gate. The router still checks model suitability.
    constexpr bool can_route_to_cloud() const noexcept { return allow_cloud_upload && network_available; }
};

// Selects a profile for one complete inference. Resource admission is a
// separate step. Ordered fallbacks also require current permission and capacity.
struct RouteDecision {
    std::string model_profile_id;
    DeploymentLocation location = DeploymentLocation::Unknown;
    std::vector<std::string> fallback_profile_ids;
    std::optional<std::uint64_t> max_input_tokens;
    std::optional<std::uint64_t> max_output_tokens;
    std::string rationale;
};

class IModelRouter {
public:
    virtual ~IModelRouter() = default;
    virtual core::Result<RouteDecision> route(const RoutingContext& context) const = 0;
};

}  // namespace concrete::model
