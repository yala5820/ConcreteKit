#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/tool/executor.hpp>
#include <concrete/contracts/tool/guard.hpp>
#include <concrete/contracts/tool/snapshot.hpp>

#include <optional>
#include <string>
#include <vector>

namespace concrete::tool {

enum class ToolInvocationStatus { Executed, Accepted, ConfirmationRequired, Rejected };

struct ConfirmationPromptInfo {
    std::string guard_name;
    std::string prompt;
    std::string arguments_fingerprint;  // Host fingerprint of the final bound action.
    core::GoalRevision goal_revision;
    core::ToolSnapshotVersion tool_snapshot_version;
};

struct ToolExecutionResult {
    ToolInvocationStatus status = ToolInvocationStatus::Rejected;
    MonotonicGuardOutcome guard_outcome;
    std::optional<ConfirmationPromptInfo> confirmation_prompt;  // ConfirmationRequired only.
    std::optional<OperationReceipt> receipt;                  // Executed or Accepted only.
    std::optional<ModelToolView> model_view;
};

// Borrow the authoritative inputs for this submission attempt only.
struct SubmissionContext {
    const core::TaskSnapshot& current_task;
    const ToolSnapshot& current_tools;
    const std::vector<std::string>& current_granted_permissions;
    const core::Value::Object& live_environment_facts;
    const std::optional<ConfirmationRecord>& confirmation;
    core::SteadyTimePoint now;
};

class IToolPipeline {
public:
    virtual ~IToolPipeline() = default;
    // Verify the call against its frozen proposed_tools first. At dispatch, recheck
    // the live task revision, tool binding, permissions, conditions and confirmation
    // expiry using submission.now. Repeat after queue wakeup, confirmation or an argument edit.
    // A guard denial or prompt is a successful result carrying the full verdict.
    // Failure is reserved for invalid inputs or infrastructure failure before submission.
    // Forward the sink to the executor and preserve each receipt before rendering.
    virtual core::Result<ToolExecutionResult> invoke(const ToolCall& call, const ToolSnapshot& proposed_tools,
        const SubmissionContext& submission, IToolReceiptSink* async_receipt_sink = nullptr) = 0;
};

}  // namespace concrete::tool
