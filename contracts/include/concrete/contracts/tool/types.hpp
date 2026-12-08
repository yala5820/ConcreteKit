#pragma once

#include <concrete/contracts/core/error.hpp>
#include <concrete/contracts/core/operation.hpp>
#include <concrete/contracts/telemetry/trace.hpp>

#include <optional>
#include <string>
#include <vector>

namespace concrete::tool {

enum class ToolRiskLevel { Low, Medium, High, Critical };
enum class ToolConfirmationPolicy { None, Optional, Required };

struct ToolDescriptor {
    std::string tool_id;
    std::string tool_version;
    std::string description;
    core::Value input_schema;
    core::SideEffectClass side_effect = core::SideEffectClass::NonIdempotent;
    ToolRiskLevel risk_level = ToolRiskLevel::High;
    ToolConfirmationPolicy confirmation_policy = ToolConfirmationPolicy::Required;
    std::vector<std::string> required_permissions;
    bool supports_idempotency_key = false;
    std::optional<core::Duration> default_timeout;
};

struct ToolCall {
    std::string call_id;
    std::string tool_id;
    std::string tool_version;
    core::ToolSnapshotVersion tool_snapshot_version;
    core::OperationId operation_id;
    core::TaskId task_id;
    core::GoalRevision goal_revision;
    core::StepId step_id;
    core::Value arguments;
    core::Value::Object host_bound_arguments;  // Reserved fields bound by the trusted host.
    std::optional<std::string> idempotency_key;
    core::Deadline deadline;
    core::CancelToken cancel_token;
    std::optional<telemetry::TraceContext> trace{};
};

struct OperationReceipt {
    core::OperationId operation_id;
    std::string call_id;
    std::string tool_id;
    std::string tool_version;
    core::OperationStatus status = core::OperationStatus::Unknown;
    core::Value raw_output;
    std::optional<core::Error> error;
    std::vector<core::ArtifactId> evidence_artifacts;
    core::SystemTimePoint observed_at{};
    bool backend_stopped_confirmed = false;
    core::SideEffectClass side_effect = core::SideEffectClass::NonIdempotent;
};

// Independently owned presentation. Rendering errors belong to this view.
struct ModelToolView {
    std::string call_id;
    std::string tool_id;
    std::string rendered_content;
    core::Value structured_summary;
    bool truncated = false;
    bool redacted = false;
    std::optional<core::Error> render_error;
};

}  // namespace concrete::tool
