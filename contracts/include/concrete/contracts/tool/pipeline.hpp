#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/tool/guard.hpp>
#include <concrete/contracts/tool/snapshot.hpp>

#include <optional>

namespace concrete::tool {

struct ToolExecutionResult {
    OperationReceipt receipt;
    MonotonicGuardOutcome guard_outcome;
    std::optional<ModelToolView> model_view;
};

class IToolPipeline {
public:
    virtual ~IToolPipeline() = default;
    // Validate schema, host bindings and versions. Aggregate authorization,
    // guard and fresh confirmation checks. Admit, record and submit. Preserve
    // the authoritative receipt before rendering. Recheck at resume or after
    // an argument change. Return an error for rejection before submission.
    virtual core::Result<ToolExecutionResult> invoke(const ToolCall& call, const ToolSnapshot& tools,
        const core::TaskSnapshot& task, const std::optional<ConfirmationRecord>& confirmation) = 0;
};

}  // namespace concrete::tool
