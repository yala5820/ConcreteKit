#include <concrete/modules/decision/react_decision_policy.hpp>

#include <limits>

namespace concrete::modules::decision {
namespace {
using concrete::decision::DecisionInput;
using model::FinishReason;

core::Value constraint_value(const model::OutputConstraint& spec) {
    core::Value::Object fields{{"required", spec.required}};
    switch (spec.mode) {
    case model::OutputConstraintMode::FreeText: return {};
    case model::OutputConstraintMode::JsonObject: fields.emplace("mode", "json_object"); break;
    case model::OutputConstraintMode::JsonSchema:
        fields.emplace("mode", "json_schema");
        fields.emplace("schema", spec.schema);
        break;
    case model::OutputConstraintMode::SamplingGrammar:
        fields.emplace("mode", "sampling_grammar");
        fields.emplace("grammar", spec.grammar);
        break;
    }
    return fields;
}

core::Decision::Proposal interpret(const DecisionInput& input, const core::InferProposal& infer, bool allow_empty) {
    const auto& response = *input.model_response;
    if (response.error) return core::FailProposal{*response.error};
    core::ErrorCode code = core::ErrorCode::BackendError;
    switch (response.finish_reason) {
    case FinishReason::Cancelled: code = core::ErrorCode::Cancelled; break;
    case FinishReason::TimedOut: code = core::ErrorCode::Timeout; break;
    case FinishReason::ContentFiltered: code = core::ErrorCode::GuardRejected; break;
    case FinishReason::Error: break;
    case FinishReason::Unknown: case FinishReason::Length: return infer;
    case FinishReason::Stop: case FinishReason::ToolCalls: {
        if (response.tool_calls.empty()) {
            if (response.finish_reason == FinishReason::Stop && (allow_empty || !response.text.empty()))
                return core::CompleteProposal{response.text, {}};
            return infer;
        }
        if (response.tool_snapshot_version && *response.tool_snapshot_version != input.tools.version()) return infer;
        std::set<std::string> ids;
        core::BatchProposal batch;
        for (const auto& call : response.tool_calls) {
            if (!input.tools.find(call.tool_id) || call.call_id.empty() || !ids.insert(call.call_id).second ||
                !call.arguments.get_if<core::Value::Object>()) return infer;
            batch.calls.emplace_back(core::ToolCallProposal{call.tool_id, call.arguments, input.tools.version(),
                                                            call.call_id, response.operation_id});
        }
        if (batch.calls.size() == 1) return std::get<core::ToolCallProposal>(std::move(batch.calls.front()));
        return batch;
    }
    }
    return core::FailProposal{{code, "Inference did not produce usable output"}};
}
}  // namespace

ReactDecisionPolicy::ReactDecisionPolicy(ReactPolicyConfig config)
    : allow_empty_final_text_(config.allow_empty_final_text), infer_{std::move(config.default_inference_purpose),
        constraint_value(config.output_constraint), std::move(config.context_requirements)} {}

core::Result<core::Decision> ReactDecisionPolicy::decide(const DecisionInput& input) {
    const auto& task = input.task.task();
    const auto& response = input.model_response;
    const bool current = response && !response->operation_id.value.empty() && response->task_id == task.task_id &&
        response->goal_revision == task.goal_revision && response->session_id == task.session_id &&
        (!input.last_observation || (!input.last_observation->is_late &&
            input.last_observation->operation_id == response->operation_id));
    bool fresh = false;
    std::uint64_t step;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& progress = progress_[task.task_id];
        if (progress.step == std::numeric_limits<std::uint64_t>::max())
            return core::Result<core::Decision>::failure({core::ErrorCode::BudgetExhausted, "Policy step counter exhausted"});
        step = ++progress.step;
        if (current) fresh = progress.consumed.insert(response->operation_id).second;
    }
    core::Decision decision;
    decision.step_id.value = task.task_id.value + "/react/" + std::to_string(step);
    decision.based_on_goal_revision = task.goal_revision;
    decision.based_on_plan_revision = task.plan_revision;
    decision.proposal = fresh ? interpret(input, infer_, allow_empty_final_text_) : core::Decision::Proposal(infer_);
    return core::Result<core::Decision>::success(std::move(decision));
}
}  // namespace concrete::modules::decision
