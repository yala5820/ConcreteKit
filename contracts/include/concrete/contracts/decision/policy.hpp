#pragma once

#include <concrete/contracts/core/decision.hpp>
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/model/types.hpp>
#include <concrete/contracts/tool/pipeline.hpp>

#include <optional>

namespace concrete::decision {

struct DecisionInput {
    core::TaskSnapshot task;
    std::optional<model::ModelResponse> model_response{};
    std::optional<core::Observation> last_observation{};
    std::optional<tool::ToolExecutionResult> last_tool_result{};
    tool::ToolSnapshot tools{};
};

class IDecisionPolicy {
public:
    virtual ~IDecisionPolicy() = default;
    // Propose one step against the supplied revisions. The runtime validates
    // correlation, authorization and freshness before submitting any action.
    virtual core::Result<core::Decision> decide(const DecisionInput& input) = 0;
};

}  // namespace concrete::decision
