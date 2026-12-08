#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/tool/types.hpp>

namespace concrete::tool {

class IToolReceiptSink {
public:
    virtual ~IToolReceiptSink() = default;
    // Deliver by original operation_id, including late evidence after task termination.
    virtual void on_receipt(OperationReceipt receipt) noexcept = 0;
};

class IToolExecutor {
public:
    virtual ~IToolExecutor() = default;
    // Failure guarantees no submission or external side effects. After submission,
    // return a terminal receipt, or Accepted followed by a terminal receipt via the
    // sink. Loss of contact after submission is an Unknown receipt on either path.
    // Without a sink, finish synchronously or reject before dispatch. The caller
    // keeps the non-owning sink alive through all deliveries, including after cancellation.
    virtual core::Result<OperationReceipt> execute(const ToolCall& call,
        IToolReceiptSink* async_receipt_sink = nullptr) = 0;
    // Idempotent signal. Only backend_stopped_confirmed acknowledges a stop.
    virtual void request_cancel(const core::OperationId& operation_id) noexcept = 0;
};

}  // namespace concrete::tool
