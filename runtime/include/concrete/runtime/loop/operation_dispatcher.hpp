#pragma once

#include <concrete/contracts/decision/policy.hpp>
#include <concrete/runtime/scheduler/event_sink.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace concrete::runtime {

enum class DispatchStatus { Accepted, CompletedSynchronously, ConfirmationRequired, Rejected };

// For a hook-issued prompt the host recomputes this binding from the final
// tool call, including every host-bound argument, before accepting approval.
std::string confirmation_fingerprint(const tool::ToolCall& call);

struct DispatchDetails {
    std::optional<tool::ToolExecutionResult> tool_result{};
    std::optional<model::ModelResponse> model_response{};
};

// For an asynchronous backend, publish typed evidence before posting its
// correlated Observation. Each dispatch has its own handle, safe across threads.
class DispatchEvidence {
public:
    void publish(core::OperationStatus status, DispatchDetails details) {
        std::lock_guard<std::mutex> guard(mutex_);
        details_.try_emplace(status, std::move(details));
    }
    DispatchDetails take(core::OperationStatus status) {
        std::lock_guard<std::mutex> guard(mutex_);
        auto entry = details_.extract(status);
        return entry.empty() ? DispatchDetails{} : std::move(entry.mapped());
    }
private:
    std::mutex mutex_;
    // An uncertain receipt and subsequent reconciliation can both be queued.
    std::map<core::OperationStatus, DispatchDetails> details_;
};

struct DispatchRequest {
    core::Operation operation;
    core::Decision::Proposal proposal;
    core::TaskSnapshot task;
    std::optional<std::string> model_call_id{};
    std::optional<core::OperationId> source_inference_operation_id{};
    std::optional<tool::ConfirmationRecord> confirmation{};
    std::optional<tool::ToolSnapshot> active_tools{};
    std::optional<tool::ToolCall> tool_call{};
    std::optional<model::ModelRequest> model_request{};
    bool inference_input_modified = false;
    std::shared_ptr<DispatchEvidence> evidence{};
    std::vector<model::OutputConstraint> required_output_constraints{};
};

struct DispatchOutcome {
    DispatchStatus status = DispatchStatus::Rejected;
    std::optional<core::Observation> observation{};
    std::optional<tool::ConfirmationPromptInfo> confirmation_prompt{};
    std::optional<core::Error> rejection_error{};
    bool recoverable = false;
    std::optional<tool::ToolExecutionResult> tool_result{};
    std::optional<model::ModelResponse> model_response{};
};

class IOperationDispatcher {
public:
    virtual ~IOperationDispatcher() = default;
    // Nonblocking submission. Recheck live authorization, schema, host bindings,
    // confirmation and versions. For patched inference inputs recheck token
    // budgets, data permissions, required output constraints and cache identity.
    // Rejected and ConfirmationRequired guarantee no external submission.
    virtual DispatchOutcome dispatch(const DispatchRequest& request, IEventSink& event_sink) = 0;
    virtual void cancel_operation(const core::OperationId& operation_id) noexcept = 0;
};

class IToolSnapshotSource {
public:
    virtual ~IToolSnapshotSource() = default;
    virtual tool::ToolSnapshot snapshot(const core::TaskSnapshot& task) = 0;
};

}  // namespace concrete::runtime
