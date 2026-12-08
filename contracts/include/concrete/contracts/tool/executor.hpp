#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/tool/types.hpp>

namespace concrete::tool {

class IToolExecutor {
public:
    virtual ~IToolExecutor() = default;
    // Execute a validated, authorized binding. A received business failure
    // or uncertain outcome is a receipt. Result::failure means no receipt.
    virtual core::Result<OperationReceipt> execute(const ToolCall& call) = 0;
    // Idempotent signal. Only backend_stopped_confirmed acknowledges a stop.
    virtual void request_cancel(const core::OperationId& operation_id) noexcept = 0;
};

}  // namespace concrete::tool
