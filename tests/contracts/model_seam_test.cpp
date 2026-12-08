#include <concrete/contracts/model/provider.hpp>
#include <concrete/contracts/model/router.hpp>

#include "ck_test.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace concrete::model;
namespace core = concrete::core;

namespace {

using Reply = core::Result<ModelResponse>;

// A single scripted request, with one observable cancellation boundary.
class StubProvider final : public IModelProvider {
public:
    StubProvider(ModelRequestId id, DeploymentLocation location, std::optional<core::Error> fault = {})
        : id_(std::move(id)), fault_(std::move(fault)) {
        caps_.model_id = "test-model";
        caps_.location = location;
        caps_.streaming = CapabilitySupport::Supported;
        caps_.cache.prefix_reuse = CapabilitySupport::Unsupported;
        caps_.cancel_granularity = CancelGranularity::ChunkBoundary;
        caps_.structured_output.json_object = CapabilitySupport::Supported;
        caps_.structured_output.json_schema_subset = CapabilitySupport::Unsupported;
    }

    const InferenceCapabilities& capabilities() const noexcept override { return caps_; }
    Reply infer(const ModelRequest& request) override { return run(request, nullptr); }
    Reply infer_stream(const ModelRequest& request, IStreamObserver& observer) override {
        return run(request, &observer);
    }
    void request_cancel(const ModelRequestId& id) noexcept override {
        if (id == id_) cancel_.cancel();
    }

private:
    Reply run(const ModelRequest& request, IStreamObserver* observer) {
        if (request.request_id != id_) return Reply::failure({core::ErrorCode::NotFound, "unknown request"});
        if (caps_.location == DeploymentLocation::Cloud && !request.allow_cloud_upload) {
            return Reply::failure({core::ErrorCode::PermissionDenied, "upload denied"});
        }
        const auto& constraint = request.output_constraint;
        if (constraint.required && !is_supported(constraint.mode_support(caps_.structured_output))) {
            return Reply::failure({core::ErrorCode::InvalidArgument, "decoder constraint unavailable"});
        }
        if (request.cancel_token.is_cancelled()) return Reply::failure({core::ErrorCode::Cancelled, "before start"});
        if (request.deadline.is_expired(std::chrono::steady_clock::now())) {
            return Reply::failure({core::ErrorCode::Timeout, "before start"});
        }

        auto response = ModelResponse::for_request(request);
        response.model_id = caps_.model_id;
        response.text = constraint.mode == OutputConstraintMode::JsonObject ? "{}" : "ready";
        response.metrics.generated_tokens = 1;
        if (observer) observer->on_event({id_, 0, TextDelta{response.text}});

        auto reason = request.cancel_token.reason();
        if (!reason) reason = cancel_.token().reason();
        if (reason) {
            response.finish_reason = FinishReason::Cancelled;
            response.error = core::Error{core::ErrorCode::Cancelled, "stop requested"};
            if (observer) observer->on_event({id_, 1, StreamCancelled{*reason, response.metrics}});
        } else if (fault_) {
            response.finish_reason = fault_->code == core::ErrorCode::Timeout ? FinishReason::TimedOut : FinishReason::Error;
            response.error = fault_;
            if (observer) observer->on_event({id_, 1, StreamFailed{*fault_, response.metrics}});
        } else {
            response.finish_reason = FinishReason::Stop;
            response.backend_stopped_confirmed = true;
            if (observer) observer->on_event({id_, 1, StreamCompleted{response}});
        }
        return Reply::success(std::move(response));
    }

    ModelRequestId id_;
    InferenceCapabilities caps_;
    std::optional<core::Error> fault_;
    core::CancelSource cancel_;
};

class Recorder final : public IStreamObserver {
public:
    void on_event(const StreamEvent& event) override {
        events.push_back(event);
        if (after_text && std::holds_alternative<TextDelta>(event.payload)) after_text();
    }
    std::vector<StreamEvent> events;
    std::function<void()> after_text;
};

// Only the cloud profile in this fixture accepts vision input.
class StubRouter final : public IModelRouter {
public:
    core::Result<RouteDecision> route(const RoutingContext& context) const override {
        using Route = core::Result<RouteDecision>;
        if (context.requires_vision && !context.allow_cloud_upload) {
            return Route::failure({core::ErrorCode::PermissionDenied, "vision requires cloud permission"});
        }
        if (context.requires_vision && !context.network_available) {
            return Route::failure({core::ErrorCode::ResourceUnavailable, "vision profile offline"});
        }
        RouteDecision choice;
        choice.location = context.requires_vision ? DeploymentLocation::Cloud : DeploymentLocation::OnDevice;
        choice.model_profile_id = context.requires_vision ? "cloud-vision" : "local-text";
        if (!context.requires_vision && context.can_route_to_cloud()) choice.fallback_profile_ids = {"cloud-vision"};
        choice.max_input_tokens = 2048;
        choice.max_output_tokens = 128;
        choice.rationale = context.requires_vision ? "vision input" : "local text available";
        return Route::success(std::move(choice));
    }
};

}  // namespace

CK_TEST(ModelProvider, RequiredConstraintsAndExplicitUploadPermission) {
    static_assert(std::has_virtual_destructor_v<IModelProvider>);
    static_assert(std::has_virtual_destructor_v<IStreamObserver>);
    ModelRequest request;
    request.request_id = ModelRequestId{"cloud-1"};
    StubProvider cloud{request.request_id, DeploymentLocation::Cloud};
    IModelProvider& provider = cloud;
    CK_EXPECT_EQ(provider.capabilities().location, DeploymentLocation::Cloud);
    const auto denied = provider.infer(request);
    CK_ASSERT_TRUE(!denied.ok());
    CK_EXPECT_EQ(denied.error().code, core::ErrorCode::PermissionDenied);

    request.allow_cloud_upload = true;
    request.stream = true;
    Recorder observer;
    for (auto mode : {OutputConstraintMode::JsonSchema, OutputConstraintMode::SamplingGrammar}) {
        request.output_constraint.mode = mode;
        const auto unavailable = provider.infer_stream(request, observer);
        CK_ASSERT_TRUE(!unavailable.ok());
        CK_EXPECT_EQ(unavailable.error().code, core::ErrorCode::InvalidArgument);
        CK_EXPECT_TRUE(observer.events.empty());
    }
    request.stream = false;
    request.output_constraint.required = false;
    const auto advisory = provider.infer(request);
    CK_ASSERT_TRUE(advisory.ok());
    CK_EXPECT_EQ(advisory.value().text, "ready");
    request.output_constraint.required = true;
    request.output_constraint.mode = OutputConstraintMode::JsonObject;
    const auto constrained = provider.infer(request);
    CK_ASSERT_TRUE(constrained.ok());
    CK_EXPECT_EQ(constrained.value().text, "{}");
    CK_EXPECT_EQ(constrained.value().model_id, provider.capabilities().model_id);
}

CK_TEST(ModelProvider, CompletedStreamMatchesReturnedResponse) {
    ModelRequest request;
    request.stream = true;
    request.request_id = ModelRequestId{"active"};
    request.goal_revision = core::GoalRevision{12};
    StubProvider local{request.request_id, DeploymentLocation::LocalServer};
    IModelProvider& provider = local;
    Recorder observer;
    observer.after_text = [&] { provider.request_cancel(ModelRequestId{"other"}); };
    const auto result = provider.infer_stream(request, observer);
    CK_ASSERT_TRUE(result.ok());
    CK_ASSERT_EQ(observer.events.size(), 2u);
    CK_ASSERT_TRUE(std::holds_alternative<TextDelta>(observer.events.front().payload));
    const auto& event = observer.events.back();
    const auto* end = std::get_if<StreamCompleted>(&event.payload);
    CK_ASSERT_TRUE(end);
    CK_EXPECT_EQ(event.request_id, request.request_id);
    CK_EXPECT_EQ(event.sequence_no, 1u);
    CK_EXPECT_EQ(end->response.request_id, result.value().request_id);
    CK_EXPECT_EQ(end->response.goal_revision, core::GoalRevision{12});
    CK_EXPECT_EQ(end->response.text, result.value().text);
    CK_EXPECT_EQ(end->response.finish_reason, FinishReason::Stop);
    CK_EXPECT_EQ(end->response.metrics.generated_tokens, result.value().metrics.generated_tokens);
    CK_EXPECT_TRUE(end->response.backend_stopped_confirmed && result.value().backend_stopped_confirmed);
}

CK_TEST(ModelProvider, PrivateCacheHintAllowsColdInference) {
    ModelRequest request;
    request.request_id = ModelRequestId{"cold"};
    request.cache_hint.emplace();
    request.cache_hint->scope.namespace_id = CacheNamespaceId{"tenant/task"};
    request.cache_hint->retention = RetentionClass::Ephemeral;
    StubProvider uncached{request.request_id, DeploymentLocation::OnDevice};
    IModelProvider& provider = uncached;
    CK_ASSERT_EQ(provider.capabilities().cache.prefix_reuse, CapabilitySupport::Unsupported);
    const auto result = provider.infer(request);
    CK_ASSERT_TRUE(result.ok());
    CK_EXPECT_EQ(result.value().finish_reason, FinishReason::Stop);
    CK_EXPECT_FALSE(result.value().metrics.reused_prompt_tokens);
    CK_EXPECT_FALSE(result.value().metrics.prompt_reuse_ratio());
}

CK_TEST(ModelProvider, CancelByIdOrTokenPreservesPartialMetrics) {
    for (const bool by_id : {false, true}) {
        ModelRequest request;
        request.request_id = ModelRequestId{"cancel"};
        request.stream = true;
        core::CancelSource source;
        request.cancel_token = source.token();
        StubProvider local{request.request_id, DeploymentLocation::OnDevice};
        IModelProvider& provider = local;
        Recorder observer;
        observer.after_text = [&] {
            if (by_id) {
                provider.request_cancel(request.request_id);
                provider.request_cancel(request.request_id);
            } else {
                source.cancel(core::CancelReason::SupersededByGoalUpdate);
            }
        };
        const auto result = provider.infer_stream(request, observer);
        CK_ASSERT_TRUE(result.ok());
        CK_ASSERT_EQ(observer.events.size(), 2u);
        const auto* end = std::get_if<StreamCancelled>(&observer.events.back().payload);
        CK_ASSERT_TRUE(end);
        CK_EXPECT_EQ(end->reason, by_id ? core::CancelReason::UserRequested : core::CancelReason::SupersededByGoalUpdate);
        CK_EXPECT_EQ(result.value().finish_reason, FinishReason::Cancelled);
        CK_EXPECT_EQ(end->metrics.generated_tokens, 1u);
        CK_EXPECT_EQ(end->metrics.generated_tokens, result.value().metrics.generated_tokens);
        CK_EXPECT_FALSE(end->backend_stopped_confirmed || result.value().backend_stopped_confirmed);
    }
}

CK_TEST(ModelProvider, TimeoutRetainsStopUncertainty) {
    ModelRequest request;
    request.request_id = ModelRequestId{"timeout"};
    request.stream = true;
    StubProvider backend{request.request_id, DeploymentLocation::LocalServer,
                         core::Error{core::ErrorCode::Timeout, "deadline after first chunk"}};
    IModelProvider& provider = backend;
    Recorder observer;
    const auto result = provider.infer_stream(request, observer);
    CK_ASSERT_TRUE(result.ok());
    CK_ASSERT_EQ(observer.events.size(), 2u);
    const auto* end = std::get_if<StreamFailed>(&observer.events.back().payload);
    CK_ASSERT_TRUE(end && result.value().error);
    CK_EXPECT_EQ(end->error.code, core::ErrorCode::Timeout);
    CK_EXPECT_EQ(result.value().finish_reason, FinishReason::TimedOut);
    CK_EXPECT_EQ(result.value().error->code, end->error.code);
    CK_EXPECT_EQ(end->metrics.generated_tokens, 1u);
    CK_EXPECT_FALSE(end->backend_stopped_confirmed || result.value().backend_stopped_confirmed);

    request.deadline = core::Deadline::at(core::SteadyTimePoint::min());
    Recorder never_started;
    const auto expired = provider.infer_stream(request, never_started);
    CK_ASSERT_TRUE(!expired.ok());
    CK_EXPECT_EQ(expired.error().code, core::ErrorCode::Timeout);
    CK_EXPECT_TRUE(never_started.events.empty());
}

CK_TEST(ModelRouter, CloudSelectionAndFallbackRequirePermissionAndNetwork) {
    static_assert(std::has_virtual_destructor_v<IModelRouter>);
    StubRouter stub;
    const IModelRouter& router = stub;
    RoutingContext context;
    CK_EXPECT_FALSE(context.allow_cloud_upload || context.network_available);
    CK_EXPECT_FALSE(context.estimated_input_tokens);
    CK_EXPECT_EQ(context.resource_pressure, ResourcePressure::Unknown);
    CK_EXPECT_EQ(context.priority, core::TaskPriority::Normal);
    CK_EXPECT_EQ(context.mode, core::ExecutionMode::Loop);
    for (bool consent : {false, true}) {
        for (bool online : {false, true}) {
            core::Task task;
            task.allow_cloud_upload = consent;
            const core::TaskSnapshot snapshot{task};
            context.allow_cloud_upload = snapshot.task().allow_cloud_upload;
            context.network_available = online;
            context.requires_vision = false;
            const auto local = router.route(context);
            CK_ASSERT_TRUE(local.ok());
            CK_EXPECT_EQ(local.value().location, DeploymentLocation::OnDevice);
            if (consent && online) {
                CK_ASSERT_EQ(local.value().fallback_profile_ids.size(), 1u);
                CK_EXPECT_EQ(local.value().fallback_profile_ids.front(), "cloud-vision");
            } else {
                CK_EXPECT_TRUE(local.value().fallback_profile_ids.empty());
            }

            context.requires_vision = true;
            const auto vision = router.route(context);
            CK_ASSERT_EQ(vision.ok(), consent && online);
            if (vision.ok()) {
                CK_EXPECT_EQ(vision.value().location, DeploymentLocation::Cloud);
                CK_EXPECT_EQ(vision.value().model_profile_id, "cloud-vision");
                CK_EXPECT_EQ(vision.value().max_input_tokens, 2048u);
                CK_EXPECT_EQ(vision.value().max_output_tokens, 128u);
            } else {
                CK_EXPECT_EQ(vision.error().code, consent ? core::ErrorCode::ResourceUnavailable
                                                         : core::ErrorCode::PermissionDenied);
            }
        }
    }
}
