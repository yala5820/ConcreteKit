#pragma once

#include <concrete/runtime/loop/loop_core.hpp>

#include <map>

namespace concrete::runtime {

// Views are valid during the step callback. Definitions are shared by all task strands.
struct PipelineStepContext {
    const core::TaskSnapshot& task;
    const std::string& pipeline_id;
    const std::string& step_id;
    const std::optional<core::Observation>& last_observation;
    const std::optional<tool::ToolExecutionResult>& last_tool_result;
    const std::optional<model::ModelResponse>& last_model_response;
    const tool::ToolSnapshot& tools;
    const core::Value& branch_state;
};

struct TransitionTo { std::string next_step_id; core::Value updated_state; };
struct SubmitOperation {
    core::Decision::Proposal proposal;
    std::string next_step_id;
    std::optional<std::string> on_error_step_id{};
    core::Value updated_state{};
};
struct Complete {
    core::CompleteProposal proposal;
    std::optional<std::string> on_needs_more_work_step_id{};
};
struct Fail { core::Error error; };
using PipelineStepAction = std::variant<TransitionTo, SubmitOperation, Complete, Fail>;
using PipelineStepFn = std::function<PipelineStepAction(const PipelineStepContext&)>;

struct PipelineDefinition {
    std::string pipeline_id;
    std::string entry_step_id;
    std::map<std::string, PipelineStepFn> steps;
    core::Result<void> validate() const;
};

struct PipelineDependencies {
    StepDriverDependencies services;
    std::vector<PipelineDefinition> definitions;
    std::function<std::string(const core::TaskSnapshot&)> select_pipeline{};
    // Protect even multi-node local cycles when the task has no explicit step limit.
    std::size_t max_consecutive_transitions = 1024;
};

class PipelineRunner final : public ITaskDriver {
public:
    static core::Result<std::unique_ptr<PipelineRunner>> create(PipelineDependencies);
    ~PipelineRunner() override;
    bool wants_terminal_event() const noexcept override { return true; }
    void on_task_event(TaskMachine&, const core::Event&, core::SteadyTimePoint) override;
    void on_scheduled_event(TaskMachine&, const core::Event&, core::SteadyTimePoint, const core::CancelToken&) override;
    bool submit_confirmation(const core::TaskId&, const core::EventId&, const core::OperationId&, tool::ConfirmationRecord);
private:
    struct Impl;
    explicit PipelineRunner(PipelineDependencies);
    std::unique_ptr<Impl> impl_;
};

}  // namespace concrete::runtime
