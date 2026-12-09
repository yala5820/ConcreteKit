#pragma once

#include <concrete/contracts/model/router.hpp>
#include <functional>

namespace concrete::modules::routing {
struct ModelProfileEntry {
    std::string profile_id;
    concrete::model::InferenceCapabilities capabilities;
    std::optional<std::uint64_t> max_input_tokens;
    std::optional<std::uint64_t> max_output_tokens;
    int preference_rank = 0;  // Lower ranks come first, ties retain configuration order.
};

class FixedModelRouter final : public concrete::model::IModelRouter {
public:
    explicit FixedModelRouter(ModelProfileEntry, std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now);
    core::Result<concrete::model::RouteDecision> route(const concrete::model::RoutingContext&) const override;
private:
    ModelProfileEntry profile_;
    std::function<core::SteadyTimePoint()> now_;
};

struct RuleBasedRouterConfig {
    std::vector<ModelProfileEntry> profiles;
    bool prefer_local = true;
    std::uint64_t cloud_escalation_token_threshold = 0;
    bool escalate_on_critical_pressure = true;
    bool require_native_tool_calling = false;
    std::function<core::SteadyTimePoint()> now = std::chrono::steady_clock::now;
};

class RuleBasedModelRouter final : public concrete::model::IModelRouter {
public:
    explicit RuleBasedModelRouter(RuleBasedRouterConfig);
    core::Result<concrete::model::RouteDecision> route(const concrete::model::RoutingContext&) const override;
private:
    RuleBasedRouterConfig config_;
    bool valid_profiles_ = true;
};
}  // namespace concrete::modules::routing
