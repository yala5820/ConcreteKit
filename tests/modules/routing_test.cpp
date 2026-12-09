#include <concrete/modules/routing/model_router.hpp>
#include "ck_test.hpp"

using namespace concrete;
using namespace concrete::modules::routing;

namespace {
ModelProfileEntry profile(std::string id, model::DeploymentLocation location, int rank) {
    ModelProfileEntry result;
    result.profile_id = std::move(id);
    result.capabilities.location = location;
    result.preference_rank = rank;
    return result;
}
using Location = model::DeploymentLocation;
using Support = model::CapabilitySupport;
}

CK_TEST(FixedRouter, EffectiveLimitsAndHardGates) {
    auto p = profile("fixed", Location::Cloud, 0);
    p.max_input_tokens = 100;
    p.capabilities.context_window_tokens = 64;
    p.max_output_tokens = 24;
    p.capabilities.max_output_tokens = 32;
    p.capabilities.vision_input = Support::Unsupported;
    p.capabilities.structured_output.json_object = Support::Unsupported;
    FixedModelRouter router(p, [] { return core::SteadyTimePoint{}; });
    model::RoutingContext ctx;
    CK_EXPECT_EQ(router.route(ctx).error().code, core::ErrorCode::PermissionDenied);
    ctx.allow_cloud_upload = true;
    CK_EXPECT_EQ(router.route(ctx).error().code, core::ErrorCode::ResourceUnavailable);
    ctx.network_available = true;
    ctx.estimated_input_tokens = 64;
    auto route = router.route(ctx);
    CK_ASSERT_TRUE(route.ok());
    CK_EXPECT_EQ(route.value().max_input_tokens, 64u);
    CK_EXPECT_EQ(route.value().max_output_tokens, 24u);
    ctx.requires_vision = true;
    CK_EXPECT_FALSE(router.route(ctx).ok());
    ctx.requires_vision = false;
    ctx.output_constraint.mode = model::OutputConstraintMode::JsonObject;
    CK_EXPECT_FALSE(router.route(ctx).ok());
    ctx.output_constraint.required = false;
    CK_EXPECT_TRUE(router.route(ctx).ok());
    ctx.estimated_input_tokens = 65;
    CK_EXPECT_FALSE(router.route(ctx).ok());
    ctx.deadline = core::Deadline::at({});
    CK_EXPECT_EQ(router.route(ctx).error().code, core::ErrorCode::Timeout);
}

CK_TEST(RuleRouter, PermissionPressureCapacityAndOrderedFallbacks) {
    auto edge = profile("edge", Location::OnDevice, 0);
    auto server = profile("server", Location::LocalServer, 2);
    auto cloud = profile("cloud", Location::Cloud, -1);
    edge.max_input_tokens = 20;
    server.capabilities.context_window_tokens = 30;
    RuleBasedRouterConfig config;
    config.profiles = {cloud, server, edge};
    config.cloud_escalation_token_threshold = 10;
    RuleBasedModelRouter router(config);
    model::RoutingContext ctx;
    for (bool allow : {true, false}) for (bool network : {true, false}) {
        ctx.allow_cloud_upload = allow;
        ctx.network_available = network;
        for (auto pressure : {model::ResourcePressure::Normal, model::ResourcePressure::Critical}) {
            ctx.resource_pressure = pressure;
            auto r = router.route(ctx);
            CK_ASSERT_TRUE(r.ok());
            const bool authorized = allow && network;
            const bool escalated = authorized && pressure == model::ResourcePressure::Critical;
            CK_EXPECT_EQ(r.value().model_profile_id, escalated ? "cloud" : "edge");
            const std::vector<std::string> expected = escalated ? std::vector<std::string>{"edge","server"} :
                (authorized ? std::vector<std::string>{"server","cloud"} : std::vector<std::string>{"server"});
            CK_EXPECT_EQ(r.value().fallback_profile_ids, expected);
        }
    }
    ctx.allow_cloud_upload = ctx.network_available = true;
    ctx.resource_pressure = model::ResourcePressure::Normal;
    ctx.estimated_input_tokens = 10;
    CK_EXPECT_EQ(router.route(ctx).value().model_profile_id, "edge");
    ctx.estimated_input_tokens = 11;
    CK_EXPECT_EQ(router.route(ctx).value().model_profile_id, "cloud");
    ctx.estimated_input_tokens = 31;
    CK_EXPECT_TRUE(router.route(ctx).value().fallback_profile_ids.empty());
    ctx.network_available = false;
    CK_EXPECT_FALSE(router.route(ctx).ok());
}

CK_TEST(RuleRouter, FiltersEveryCandidateBeforeRanking) {
    RuleBasedRouterConfig config;
    auto a = profile("a", Location::LocalServer, -1);
    auto b = profile("b", Location::OnDevice, -2);
    auto c = profile("c", Location::Cloud, -3);
    auto d = profile("d", Location::OnDevice, 0);
    a.capabilities.structured_output.native_tool_calling = Support::Unsupported;
    b.capabilities.vision_input = Support::Unsupported;
    c.capabilities.structured_output.json_schema_subset = Support::Unsupported;
    config.profiles = {a,b,c,d};
    config.require_native_tool_calling = true;
    model::RoutingContext ctx;
    ctx.allow_cloud_upload = ctx.network_available = ctx.requires_tools = ctx.requires_vision = true;
    ctx.output_constraint.mode = model::OutputConstraintMode::JsonSchema;
    auto r = RuleBasedModelRouter(config).route(ctx);
    CK_ASSERT_TRUE(r.ok());
    CK_EXPECT_EQ(r.value().model_profile_id, "d");
    CK_EXPECT_TRUE(r.value().fallback_profile_ids.empty());
}
