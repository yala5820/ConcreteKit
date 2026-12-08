#pragma once

#include <concrete/contracts/core/task.hpp>

#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace concrete::core {

enum class DecisionKind {
    Infer, ExecuteTool, ExecuteWorkflow, ExecuteBatch, Delegate, Wait, AskUser, Complete, Fail
};

struct InferProposal {
    static constexpr auto kind = DecisionKind::Infer;
    std::string purpose;
    Value constraints;
    Value context_requirements;
};

struct ToolCallProposal {
    static constexpr auto kind = DecisionKind::ExecuteTool;
    std::string tool_id;
    Value arguments;
    std::optional<ToolSnapshotVersion> tool_snapshot_version;
    // Preserve ModelToolCall::call_id for Message::tool_call_id, including batch items.
    // For a direct rule or pipeline call the host may generate the ID at dispatch.
    std::optional<std::string> model_call_id{};
    // Identifies the inference that was shown the frozen tool set.
    std::optional<OperationId> source_inference_operation_id{};
};

struct WorkflowProposal {
    static constexpr auto kind = DecisionKind::ExecuteWorkflow;
    std::string workflow_id;
    Value arguments;
};

struct BatchProposal {
    static constexpr auto kind = DecisionKind::ExecuteBatch;
    // Independently dispatchable calls. Dependencies must be satisfied before submission.
    using Call = std::variant<InferProposal, ToolCallProposal, WorkflowProposal>;
    std::vector<Call> calls;
};

enum class JoinPolicy { Any, All, BestEffort };

struct DelegateProposal {
    static constexpr auto kind = DecisionKind::Delegate;
    std::vector<TaskGoal> goals;
    ExecutionMode target_mode = ExecutionMode::Loop;
    JoinPolicy join_policy = JoinPolicy::All;
    TaskBudget child_budget;
};

struct WaitProposal {
    static constexpr auto kind = DecisionKind::Wait;
    std::string signal;
    Deadline deadline;
};

struct AskUserProposal {
    static constexpr auto kind = DecisionKind::AskUser;
    std::string question;
    Deadline deadline;
};

struct CompleteProposal {
    static constexpr auto kind = DecisionKind::Complete;
    Value output;
    std::vector<ArtifactId> evidence_artifacts;
};

struct FailProposal {
    static constexpr auto kind = DecisionKind::Fail;
    Error error;
};

struct Decision {
    using Proposal = std::variant<InferProposal, ToolCallProposal, WorkflowProposal, BatchProposal,
                                  DelegateProposal, WaitProposal, AskUserProposal, CompleteProposal, FailProposal>;
    StepId step_id;
    GoalRevision based_on_goal_revision;
    std::optional<PlanRevision> based_on_plan_revision;
    std::string rationale;
    Proposal proposal;

    DecisionKind kind() const {
        return std::visit([](const auto& item) { return item.kind; }, proposal);
    }
};

}  // namespace concrete::core
