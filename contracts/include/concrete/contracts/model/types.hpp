#pragma once

#include <concrete/contracts/core/cancel.hpp>
#include <concrete/contracts/core/error.hpp>
#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/time.hpp>
#include <concrete/contracts/core/value.hpp>
#include <concrete/contracts/model/cache.hpp>
#include <concrete/contracts/model/metrics.hpp>
#include <concrete/contracts/model/output_constraint.hpp>
#include <concrete/contracts/telemetry/trace.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace concrete::model {

using ModelRequestId = core::Id<struct ModelRequestTag>;

enum class MessageRole { System, User, Assistant, Tool };

struct TextPart {
    std::string text;
};

struct ArtifactPart {
    core::ArtifactId artifact_id;
    std::string media_type;
    std::optional<std::string> description;
};

using ContentPart = std::variant<TextPart, ArtifactPart>;

// A complete candidate call. The consumer validates arguments, binding and
// authorization before execution. raw_arguments preserves backend text for audit.
struct ModelToolCall {
    std::string call_id;
    std::string tool_id;
    core::Value arguments;
    std::string raw_arguments;
};

struct Message {
    MessageRole role = MessageRole::User;
    std::vector<ContentPart> content;
    std::vector<ModelToolCall> tool_calls;     // Assistant's complete calls.
    std::optional<std::string> tool_call_id;  // Tool reply to one such call.
};

struct ModelToolSpec {
    std::string tool_id;
    std::string description;
    core::Value input_schema;
    std::string tool_version;  // Opaque version of this individual tool.
};

struct ModelToolSet {
    core::ToolSnapshotVersion tool_snapshot_version;
    std::vector<ModelToolSpec> tools;
};

struct SamplingParams {
    std::optional<double> temperature;
    std::optional<double> top_p;
    std::optional<std::uint64_t> top_k;
    std::optional<std::uint64_t> seed;
    std::optional<std::uint64_t> max_output_tokens;
    std::optional<std::vector<std::string>> stop_sequences;
};

struct ModelRequest {
    ModelRequestId request_id;
    core::TaskId task_id;
    core::SessionId session_id;
    core::GoalRevision goal_revision;
    core::StepId step_id;
    core::OperationId operation_id;
    std::string model_profile_id;
    std::vector<Message> messages;
    std::optional<ModelToolSet> tools;
    OutputConstraint output_constraint;
    SamplingParams sampling;
    std::optional<std::uint64_t> max_input_tokens;
    core::Deadline deadline;
    core::CancelToken cancel_token;
    std::optional<CacheHint> cache_hint;  // Absence grants no cross-task sharing.
    bool stream = false;
    bool allow_cloud_upload = false;
    std::optional<telemetry::TraceContext> trace{};
};

enum class FinishReason { Unknown, Stop, ToolCalls, Length, ContentFiltered, Cancelled, TimedOut, Error };

struct ModelResponse {
    ModelRequestId request_id;
    core::TaskId task_id;
    core::SessionId session_id;
    core::GoalRevision goal_revision;
    core::StepId step_id;
    core::OperationId operation_id;
    std::optional<core::ToolSnapshotVersion> tool_snapshot_version;
    std::string model_id;
    std::string text;
    std::vector<ModelToolCall> tool_calls;
    FinishReason finish_reason = FinishReason::Unknown;
    std::optional<core::Error> error;
    InferenceMetrics metrics;
    // Set only on confirmed backend completion or an explicit stop acknowledgement.
    bool backend_stopped_confirmed = false;

    // Echo the submitted step's identity even if the task has since advanced.
    static ModelResponse for_request(const ModelRequest& request) {
        ModelResponse response;
        response.request_id = request.request_id;
        response.task_id = request.task_id;
        response.session_id = request.session_id;
        response.goal_revision = request.goal_revision;
        response.step_id = request.step_id;
        response.operation_id = request.operation_id;
        if (request.tools) response.tool_snapshot_version = request.tools->tool_snapshot_version;
        return response;
    }
};

}  // namespace concrete::model
