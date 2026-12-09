#pragma once

#include <concrete/modules/context/default_context_builder.hpp>
#include <concrete/modules/model/inference_service.hpp>
#include <concrete/modules/session/append_only_session_log.hpp>
#include <concrete/modules/tools/tool_pipeline.hpp>
#include <concrete/runtime/loop/operation_dispatcher.hpp>
#include <concrete/runtime/scheduler/task_scheduler.hpp>

#include <atomic>
#include <deque>

namespace minimal {
using namespace concrete;

class Dispatcher final : public runtime::IOperationDispatcher, public runtime::IToolSnapshotSource,
                         private tool::IToolReceiptSink {
public:
    Dispatcher(tool::ToolSnapshot catalog, runtime::TaskScheduler&, runtime::IExecutor&,
        modules::session::AppendOnlySessionEventLog&, modules::context::DefaultContextBuilder&,
        const modules::context::ITokenEstimator&, const model::IModelRouter&, modules::model::InferenceService&,
        modules::tools::ToolPipeline&, const modules::tools::IToolResultRenderer&);
    tool::ToolSnapshot snapshot(const core::TaskSnapshot&) override { return catalog_; }
    runtime::DispatchOutcome dispatch(const runtime::DispatchRequest&, runtime::IEventSink&) override;
    void cancel_operation(const core::OperationId&) noexcept override;
    void set_access(std::vector<std::string> permissions, bool ready);

private:
    struct Delivery {
        core::Operation operation;
        core::SessionId session;
        std::shared_ptr<runtime::DispatchEvidence> evidence;
        runtime::IEventSink& sink;
        void post(core::Observation, runtime::DispatchDetails) const;
    };
    struct ToolFlight {
        Delivery delivery;
        tool::ToolCall call;
        std::optional<tool::MonotonicGuardOutcome> authorization{};
        std::deque<tool::OperationReceipt> pending{};
        bool draining = false;
    };

    runtime::DispatchOutcome infer(const runtime::DispatchRequest&, const Delivery&);
    runtime::DispatchOutcome invoke(const runtime::DispatchRequest&, const Delivery&);
    void on_receipt(tool::OperationReceipt) noexcept override;
    void drain_receipts(const std::shared_ptr<ToolFlight>&);
    void finish_tool(const ToolFlight&, tool::ToolExecutionResult);
    core::Result<session::SessionEventSequence> append(const Delivery&, session::SessionEventKind, core::Value);

    tool::ToolSnapshot catalog_;
    runtime::TaskScheduler& scheduler_;
    runtime::IExecutor& worker_;
    modules::session::AppendOnlySessionEventLog& log_;
    modules::context::DefaultContextBuilder& context_;
    const modules::context::ITokenEstimator& estimator_;
    const model::IModelRouter& router_;
    modules::model::InferenceService& inference_;
    modules::tools::ToolPipeline& pipeline_;
    const modules::tools::IToolResultRenderer& renderer_;
    std::mutex mutex_;
    std::vector<std::string> permissions_{"counter.read", "counter.write"};
    core::Value::Object facts_{{"ready", true}};
    std::map<core::OperationId, std::shared_ptr<ToolFlight>> flights_;
    std::atomic<std::uint64_t> event_sequence_{0};
};
}  // namespace minimal
