#include <concrete/modules/routing/model_router.hpp>

#include <algorithm>
#include <set>

namespace concrete::modules::routing {
namespace {
using Result = core::Result<model::RouteDecision>;
using Limit = std::optional<std::uint64_t>;
using Location = model::DeploymentLocation;
Limit tighter(Limit policy, Limit backend) {
    if (!policy) return backend;
    if (!backend) return policy;
    return std::min(*policy, *backend);
}
std::optional<core::Error> unsuitable(const ModelProfileEntry& profile, const model::RoutingContext& ctx,
                                      bool require_native) {
    using Code = core::ErrorCode;
    constexpr auto unsupported = model::CapabilitySupport::Unsupported;
    const auto& caps = profile.capabilities;
    if (profile.profile_id.empty()) return core::Error{Code::InvalidArgument, "Empty model profile"};
    if (caps.location == Location::Cloud && !ctx.can_route_to_cloud())
        return core::Error{ctx.allow_cloud_upload ? Code::ResourceUnavailable : Code::PermissionDenied,
                           "Cloud route requires permission and connectivity"};
    if ((ctx.requires_vision && caps.vision_input == unsupported) ||
        (ctx.output_constraint.required && ctx.output_constraint.mode_support(caps.structured_output) == unsupported) ||
        (ctx.requires_tools && require_native && caps.structured_output.native_tool_calling == unsupported))
        return core::Error{Code::ResourceUnavailable, "Required model feature unavailable"};
    auto limit = tighter(profile.max_input_tokens, caps.context_window_tokens);
    if (limit && ctx.estimated_input_tokens && *ctx.estimated_input_tokens > *limit)
        return core::Error{Code::ResourceUnavailable, "Input exceeds profile capacity"};
    return {};
}

model::RouteDecision choose(const ModelProfileEntry& profile, const char* rationale) {
    return {profile.profile_id, profile.capabilities.location, {},
            tighter(profile.max_input_tokens, profile.capabilities.context_window_tokens),
            tighter(profile.max_output_tokens, profile.capabilities.max_output_tokens), rationale};
}
}  // namespace

FixedModelRouter::FixedModelRouter(ModelProfileEntry profile, std::function<core::SteadyTimePoint()> now)
    : profile_(std::move(profile)), now_(now ? std::move(now) : std::chrono::steady_clock::now) {}
Result FixedModelRouter::route(const model::RoutingContext& ctx) const {
    if (ctx.deadline.is_expired(now_())) return Result::failure({core::ErrorCode::Timeout, "Routing deadline elapsed"});
    if (auto error = unsuitable(profile_, ctx, false)) return Result::failure(*error);
    return Result::success(choose(profile_, "Fixed model profile"));
}

RuleBasedModelRouter::RuleBasedModelRouter(RuleBasedRouterConfig config) : config_(std::move(config)) {
    if (!config_.now) config_.now = std::chrono::steady_clock::now;
    std::set<std::string> ids;
    for (const auto& p : config_.profiles) {
        if (p.profile_id.empty() || !ids.insert(p.profile_id).second) valid_profiles_ = false;
    }
    std::stable_sort(config_.profiles.begin(), config_.profiles.end(), [](const auto& a, const auto& b) {
        return a.preference_rank < b.preference_rank;
    });
}
Result RuleBasedModelRouter::route(const model::RoutingContext& ctx) const {
    if (ctx.deadline.is_expired(config_.now())) return Result::failure({core::ErrorCode::Timeout, "Routing deadline elapsed"});
    if (!valid_profiles_) return Result::failure({core::ErrorCode::InvalidArgument, "Model profile IDs must be unique and nonempty"});
    std::vector<const ModelProfileEntry*> profiles;
    for (const auto& profile : config_.profiles) {
        if (!unsuitable(profile, ctx, config_.require_native_tool_calling)) profiles.push_back(&profile);
    }
    if (profiles.empty()) return Result::failure({core::ErrorCode::ResourceUnavailable, "No eligible model profile"});
    const bool escalate = (config_.escalate_on_critical_pressure && ctx.resource_pressure == model::ResourcePressure::Critical) ||
        (config_.cloud_escalation_token_threshold && ctx.estimated_input_tokens &&
         *ctx.estimated_input_tokens > config_.cloud_escalation_token_threshold);
    if (escalate || config_.prefer_local) {
        std::stable_partition(profiles.begin(), profiles.end(), [&](const auto* p) {
            const auto location = p->capabilities.location;
            return escalate ? location == Location::Cloud : location == Location::OnDevice || location == Location::LocalServer;
        });
    }
    auto route = choose(*profiles.front(), escalate ? "Ranked for pressure or input size" : "Configured profile preference");
    for (std::size_t i = 1; i < profiles.size(); ++i) route.fallback_profile_ids.push_back(profiles[i]->profile_id);
    return Result::success(std::move(route));
}
}  // namespace concrete::modules::routing
