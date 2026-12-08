#include <concrete/contracts/model/stream.hpp>

#include "ck_test.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

using namespace concrete::model;
namespace core = concrete::core;
using namespace std::chrono_literals;

CK_TEST(ModelCapabilities, UnknownUntilReported) {
    using S = CapabilitySupport;
    static_assert(!is_known(S::Unknown) && !is_supported(S::Unknown));
    static_assert(is_known(S::Unsupported) && !is_supported(S::Unsupported));
    static_assert(is_known(S::Supported) && is_supported(S::Supported));
    InferenceCapabilities caps;
    CK_EXPECT_EQ(caps.location, DeploymentLocation::Unknown);
    CK_EXPECT_EQ(caps.cancel_granularity, CancelGranularity::Unknown);
    CK_EXPECT_FALSE(caps.context_window_tokens || caps.max_output_tokens || caps.max_concurrency);
    CK_EXPECT_FALSE(caps.resident_memory_bytes || caps.peak_workspace_bytes);
    const auto& output = caps.structured_output;
    const auto& cache = caps.cache;
    for (const auto field : {caps.streaming, caps.vision_input, caps.audio_input,
                             output.native_tool_calling, output.parallel_tool_calling,
                             output.json_object, output.json_schema_subset, output.sampling_grammar,
                             cache.prefix_reuse, cache.session_affinity, cache.physical_prefix_sharing,
                             cache.cache_retention_hints, cache.cache_offload, cache.cache_pool_resize}) {
        CK_EXPECT_EQ(field, S::Unknown);
    }
    caps.cache.prefix_reuse = S::Supported;
    CK_EXPECT_EQ(caps.cache.physical_prefix_sharing, S::Unknown);
    caps.cancel_granularity = CancelGranularity::None;
    CK_EXPECT_NE(caps.cancel_granularity, CancelGranularity::Unknown);
}

CK_TEST(ModelCache, DefaultIsolationAndHostHints) {
    CacheHint hint;
    CK_EXPECT_EQ(hint.scope.kind, CacheScopeKind::PrivateTask);
    CK_EXPECT_TRUE(hint.scope.require_strict_isolation);
    CK_EXPECT_TRUE(hint.scope.namespace_id.value.empty());
    CK_EXPECT_FALSE(hint.session_affinity);
    CK_EXPECT_FALSE(hint.compatibility_tag);
    CK_EXPECT_EQ(hint.retention, RetentionClass::Default);
    static_assert(!std::is_convertible_v<std::string, CacheNamespaceId>);

    hint.scope = {CacheScopeKind::AuthorizedSession, CacheNamespaceId{"tenant-7/session-4"}, true};
    hint.session_affinity = core::SessionId{"session-4"};
    hint.compatibility_tag = "weights-v2/template-v1";
    hint.retention = RetentionClass::Session;
    ModelRequest request;
    request.cache_hint = hint;
    hint.scope = {CacheScopeKind::ProductPublicReadOnly, CacheNamespaceId{"public/catalog"}, true};
    hint.retention = RetentionClass::HighFrequencyPublic;
    CK_ASSERT_TRUE(request.cache_hint);
    CK_EXPECT_EQ(request.cache_hint->scope.kind, CacheScopeKind::AuthorizedSession);
    CK_EXPECT_EQ(request.cache_hint->scope.namespace_id, CacheNamespaceId{"tenant-7/session-4"});
    CK_EXPECT_EQ(request.cache_hint->session_affinity, core::SessionId{"session-4"});
    CK_EXPECT_EQ(request.cache_hint->compatibility_tag, "weights-v2/template-v1");
    CK_EXPECT_EQ(request.cache_hint->retention, RetentionClass::Session);
    CK_EXPECT_FALSE(request.allow_cloud_upload);
}

CK_TEST(ModelMetrics, SeparatesUnknownFromMeasuredZero) {
    InferenceMetrics metrics;
    CK_EXPECT_FALSE(metrics.prompt_tokens || metrics.generated_tokens || metrics.reused_prompt_tokens);
    CK_EXPECT_FALSE(metrics.kv_pool_allocated_bytes || metrics.kv_active_bytes || metrics.kv_reclaimable_bytes);
    CK_EXPECT_FALSE(metrics.queue_time || metrics.prefill_time || metrics.time_to_first_token ||
                    metrics.decode_time || metrics.total_time);
    CK_EXPECT_EQ(metrics.timing_source, MetricSource::Unknown);
    CK_EXPECT_EQ(metrics.cache_metrics_source, MetricSource::Unknown);
    metrics.queue_time = 0ms;
    metrics.timing_source = MetricSource::HostMeasured;
    metrics.kv_reclaimable_bytes = 0;
    metrics.cache_metrics_source = MetricSource::BackendReported;
    CK_EXPECT_EQ(metrics.queue_time, 0ms);
    CK_EXPECT_EQ(metrics.kv_reclaimable_bytes, 0u);
    CK_EXPECT_FALSE(metrics.prefill_time || metrics.kv_active_bytes);
}

CK_TEST(ModelMetrics, PromptReuseRatioBoundaries) {
    using Count = std::optional<std::uint64_t>;
    struct Case { Count prompt; Count reused; std::optional<double> expected; };
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    const Case cases[] = {
        {{}, {}, {}}, {{}, 2, {}}, {8, {}, {}}, {0, 0, {}}, {0, 1, {}},
        {8, 0, 0.0}, {8, 2, 0.25}, {8, 8, 1.0}, {8, 9, {}},
        {max, max, 1.0}, {max - 1, max, {}},
    };
    for (const auto& row : cases) {
        InferenceMetrics metrics;
        metrics.prompt_tokens = row.prompt;
        metrics.reused_prompt_tokens = row.reused;
        CK_EXPECT_EQ(metrics.prompt_reuse_ratio(), row.expected);
    }
}

CK_TEST(ModelRequest, SafeDefaultsAndModeSpecificSupport) {
    const ModelRequest request;
    static_assert(!std::is_same_v<ModelRequestId, core::OperationId>);
    CK_EXPECT_FALSE(request.allow_cloud_upload || request.stream);
    CK_EXPECT_FALSE(request.tools || request.cache_hint || request.max_input_tokens);
    CK_EXPECT_FALSE(request.deadline.remaining(core::SteadyTimePoint{}));
    CK_EXPECT_FALSE(request.cancel_token.is_cancelled());
    const auto& sampling = request.sampling;
    CK_EXPECT_FALSE(sampling.temperature || sampling.top_p || sampling.top_k || sampling.seed ||
                    sampling.max_output_tokens || sampling.stop_sequences);
    CK_EXPECT_EQ(request.output_constraint.mode, OutputConstraintMode::FreeText);
    CK_EXPECT_TRUE(request.output_constraint.required);
    StructuredOutputCapabilities caps;
    caps.json_object = CapabilitySupport::Unsupported;
    caps.json_schema_subset = CapabilitySupport::Supported;
    OutputConstraint constraint;
    CK_EXPECT_EQ(constraint.mode_support(caps), CapabilitySupport::Supported);
    constraint.mode = OutputConstraintMode::JsonObject;
    CK_EXPECT_EQ(constraint.mode_support(caps), CapabilitySupport::Unsupported);
    constraint.mode = OutputConstraintMode::JsonSchema;
    constraint.schema = core::Value::Object{{"type", "object"}};
    CK_EXPECT_EQ(constraint.mode_support(caps), CapabilitySupport::Supported);
    constraint.mode = OutputConstraintMode::SamplingGrammar;
    constraint.grammar = "root ::= [0-9]";
    CK_EXPECT_EQ(constraint.mode_support(caps), CapabilitySupport::Unknown);
}

CK_TEST(ModelRequest, MultimodalMessageAndToolReplyOwnTheirContent) {
    ModelRequest request;
    Message user;
    user.role = MessageRole::User;
    user.content = {TextPart{"inspect"}, ArtifactPart{core::ArtifactId{"frame-1"}, "image/png", "front"}};
    request.messages.push_back(user);
    user.content.clear();
    const auto& parts = request.messages.front().content;
    CK_ASSERT_EQ(parts.size(), 2u);
    const auto* text = std::get_if<TextPart>(&parts.front());
    const auto* image = std::get_if<ArtifactPart>(&parts.back());
    CK_ASSERT_TRUE(text && image);
    CK_EXPECT_EQ(text->text, "inspect");
    const auto& [id, media_type, description] = *image;
    CK_EXPECT_EQ(id, core::ArtifactId{"frame-1"});
    CK_EXPECT_EQ(media_type, "image/png");
    CK_EXPECT_EQ(description, "front");

    Message assistant;
    assistant.role = MessageRole::Assistant;
    assistant.tool_calls.push_back({"call-7", "read", core::Value::Object{}, "{}"});
    Message reply;
    reply.role = MessageRole::Tool;
    reply.tool_call_id = assistant.tool_calls.front().call_id;
    reply.content.push_back(TextPart{"ready"});
    request.messages.push_back(assistant);
    request.messages.push_back(reply);
    CK_EXPECT_EQ(request.messages.back().tool_call_id, request.messages[1].tool_calls.front().call_id);
}

CK_TEST(ModelResponse, EchoesSubmittedRevisionAndVisibleToolSet) {
    ModelRequest request;
    request.request_id = ModelRequestId{"req-1"};
    request.task_id = core::TaskId{"task"};
    request.session_id = core::SessionId{"session"};
    request.goal_revision = core::GoalRevision{2};
    request.step_id = core::StepId{"step"};
    request.operation_id = core::OperationId{"op"};
    CK_EXPECT_FALSE(ModelResponse::for_request(request).tool_snapshot_version);
    request.tools = ModelToolSet{core::ToolSnapshotVersion{0}, {}};
    CK_EXPECT_EQ(ModelResponse::for_request(request).tool_snapshot_version, core::ToolSnapshotVersion{0});
    const core::Value schema = core::Value::Object{{"type", "object"}};
    request.tools = ModelToolSet{core::ToolSnapshotVersion{5}, {{"read", "Read a sample", schema, "v2"}}};
    const auto submitted = request;
    const auto response = ModelResponse::for_request(submitted);
    request.tools->tools.front().input_schema = nullptr;
    request.tools->tool_snapshot_version = core::ToolSnapshotVersion{6};
    request.goal_revision = core::GoalRevision{3};
    const auto& visible = submitted.tools->tools.front();
    CK_EXPECT_EQ(visible.input_schema, schema);
    CK_EXPECT_EQ(visible.tool_version, "v2");
    CK_EXPECT_EQ(response.request_id, ModelRequestId{"req-1"});
    CK_EXPECT_EQ(response.task_id, core::TaskId{"task"});
    CK_EXPECT_EQ(response.session_id, core::SessionId{"session"});
    CK_EXPECT_EQ(response.goal_revision, core::GoalRevision{2});
    CK_EXPECT_EQ(response.step_id, core::StepId{"step"});
    CK_EXPECT_EQ(response.operation_id, core::OperationId{"op"});
    CK_EXPECT_EQ(response.tool_snapshot_version, core::ToolSnapshotVersion{5});
    CK_EXPECT_EQ(response.finish_reason, FinishReason::Unknown);
    CK_EXPECT_FALSE(response.backend_stopped_confirmed || response.error);
}

CK_TEST(ModelStream, ToolFragmentsRemainDistinctFromCompleteCalls) {
    static_assert(std::variant_size_v<StreamEvent::Payload> == 5);
    static_assert(!std::is_convertible_v<ToolCallDelta, ModelToolCall>);
    ModelRequest request;
    request.request_id = ModelRequestId{"stream"};
    request.tools = ModelToolSet{core::ToolSnapshotVersion{7}, {{"read", "Read", {}, "v1"}}};
    auto response = ModelResponse::for_request(request);
    response.tool_calls.push_back({"call-1", "read", core::Value::Object{{"n", 3}}, R"({"n":3})"});
    response.finish_reason = FinishReason::ToolCalls;
    response.backend_stopped_confirmed = true;
    const std::vector<StreamEvent> events{
        {request.request_id, 0, TextDelta{"checking"}},
        {request.request_id, 1, ToolCallDelta{0, "call-", "re", R"({"n":)"}},
        {request.request_id, 2, ToolCallDelta{0, "1", "ad", "3}"}},
        {request.request_id, 3, StreamCompleted{response}},
    };
    response.tool_calls.clear();
    for (std::size_t i = 0; i < events.size(); ++i) {
        CK_EXPECT_EQ(events[i].request_id, request.request_id);
        CK_EXPECT_EQ(events[i].sequence_no, i);
    }
    CK_ASSERT_TRUE(std::holds_alternative<TextDelta>(events[0].payload));
    const auto* first = std::get_if<ToolCallDelta>(&events[1].payload);
    const auto* last = std::get_if<ToolCallDelta>(&events[2].payload);
    const auto* final = std::get_if<StreamCompleted>(&events[3].payload);
    CK_ASSERT_TRUE(first && last && final);
    CK_ASSERT_EQ(final->response.tool_calls.size(), 1u);
    const auto& call = final->response.tool_calls.front();
    CK_EXPECT_EQ(first->call_index, last->call_index);
    CK_EXPECT_EQ(first->call_id_fragment + last->call_id_fragment, call.call_id);
    CK_EXPECT_EQ(first->tool_id_fragment + last->tool_id_fragment, call.tool_id);
    CK_EXPECT_EQ(first->arguments_fragment + last->arguments_fragment, call.raw_arguments);
    CK_EXPECT_EQ(call.arguments, core::Value(core::Value::Object{{"n", 3}}));
    CK_EXPECT_EQ(final->response.tool_snapshot_version, core::ToolSnapshotVersion{7});
    CK_EXPECT_TRUE(final->response.backend_stopped_confirmed);
}
