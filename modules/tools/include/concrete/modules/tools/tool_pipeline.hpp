#pragma once

#include <concrete/contracts/resource/manager.hpp>
#include <concrete/contracts/tool/registry.hpp>
#include <concrete/governance/monotonic_guard.hpp>
#include <concrete/modules/tools/tool_renderer.hpp>

#include <functional>
#include <map>
#include <memory>

namespace concrete::modules::tools {

using HostArgumentBinder = std::function<core::Result<core::Value::Object>(
    const tool::ToolCall&, const tool::ToolDescriptor&, const tool::SubmissionContext&)>;
using ResourceRequestBuilder = std::function<resource::ResourceRequest(
    const tool::ToolCall&, const tool::ToolDescriptor&, const tool::SubmissionContext&)>;

struct ToolRetryPolicy {
    std::size_t max_attempts = 1;
};

struct ToolPipelineDependencies {
    const tool::IToolRegistry& registry;
    std::map<std::string, tool::IToolExecutor*> executors;
    governance::MonotonicGuardChain guard_chain;
    HostArgumentBinder host_argument_binder{};
    resource::IResourceManager* resource_manager = nullptr;
    ResourceRequestBuilder resource_request_builder{};
    const IToolResultRenderer* renderer = nullptr;
    ToolRetryPolicy retry_policy{};
};

// Keep the pipeline, borrowed dependencies and downstream sinks alive through
// every executor delivery, including cancellation races and late stop evidence.
class ToolPipeline final : public tool::IToolPipeline {
public:
    explicit ToolPipeline(ToolPipelineDependencies dependencies);
    ~ToolPipeline() override;
    core::Result<tool::ToolExecutionResult> invoke(const tool::ToolCall&, const tool::ToolSnapshot& proposed_tools,
        const tool::SubmissionContext&, tool::IToolReceiptSink* async_receipt_sink = nullptr) override;
    void request_cancel(const core::OperationId&) noexcept;
    void reconcile_receipt(const tool::OperationReceipt&) noexcept;
private:
    class Operations;
    const ToolPipelineDependencies dependencies_;
    DefaultToolResultRenderer default_renderer_;
    std::unique_ptr<Operations> operations_;
};

}  // namespace concrete::modules::tools
