#include <concrete/contracts/decision/policy.hpp>
#include <concrete/contracts/model/provider.hpp>

#include "ck_test.hpp"
#include "sample_engine.hpp"
#include "sample_tool_pipeline.hpp"
#include "single_slot_manager.hpp"

#include <array>
#include <chrono>
#include <functional>
#include <map>
#include <utility>

namespace {
using namespace concrete;
using namespace std::chrono_literals;
using Invocation = tool::ToolInvocationStatus;
using OpStatus = core::OperationStatus;
using Result = core::Result<tool::ToolExecutionResult>;
constexpr std::array modes{core::ExecutionMode::Loop, core::ExecutionMode::Pipeline};

struct TaskSession {
    std::vector<core::OutputDirective> output;
    test::app::EngineStub host;
    api::IAgentEngine& engine = host;
    api::SubmitTaskReceipt task;

    explicit TaskSession(core::ExecutionMode mode) {
        host.state = api::ReadinessState::ServiceReady;
        api::SubmitTaskRequest request;
        request.session_id = core::SessionId{"session"};
        request.requested_mode = mode;
        task = engine.submit_task(request, std::make_shared<test::app::Recorder>(output)).value();
    }
    core::TaskSnapshot snapshot() const { return engine.query_task(task.task_id).value(); }
};

tool::ToolSnapshot sample_tools(unsigned revision = 8, std::string version = "v1") {
    tool::ToolDescriptor descriptor;
    descriptor.tool_id = "sample";
    descriptor.tool_version = std::move(version);
    descriptor.side_effect = core::SideEffectClass::ReadOnly;
    descriptor.required_permissions = {"view"};
    descriptor.confirmation_policy = tool::ToolConfirmationPolicy::None;
    return tool::ToolSnapshot::create(core::ToolSnapshotVersion{revision}, {descriptor}).value();
}

struct Submission {
    tool::ToolSnapshot proposed = sample_tools();
    tool::ToolSnapshot current = proposed;
    std::vector<std::string> permissions{"view"};
    core::Value::Object facts{{"ready", true}};
    std::optional<tool::ConfirmationRecord> confirmation;
    core::SteadyTimePoint now{100ms};

    tool::ToolCall call(const api::SubmitTaskReceipt& task, core::OperationId operation) const {
        tool::ToolCall call;
        const auto& spec = proposed.tools().front();
        call.call_id = operation.value;
        call.tool_id = spec.tool_id;
        call.tool_version = spec.tool_version;
        call.tool_snapshot_version = proposed.version();
        call.operation_id = std::move(operation);
        call.task_id = task.task_id;
        call.goal_revision = task.goal_revision;
        call.step_id = core::StepId{"act"};
        call.arguments = core::Value::Object{};
        call.host_bound_arguments["device"] = "probe-1";
        return call;
    }
    Result invoke(tool::IToolPipeline& pipeline, const tool::ToolCall& call, const TaskSession& task,
                  tool::IToolReceiptSink* sink = nullptr) const {
        const auto snapshot = task.snapshot();
        return pipeline.invoke(call, proposed, {snapshot, current, permissions, facts, confirmation, now}, sink);
    }
};

// The test backend schedules callbacks on a manually driven event queue. Tests
// can deliver completions out of order without sleeps or access to executor internals.
struct Backend {
    std::vector<tool::ToolCall> submitted;
    std::vector<core::OperationId> cancellations;
    std::vector<std::function<void(OpStatus)>> completions;
};

class SampleExecutor final : public tool::IToolExecutor {
public:
    SampleExecutor(Backend& backend, bool async) : backend_(backend), async_(async) {}
    core::Result<tool::OperationReceipt> execute(const tool::ToolCall& call, tool::IToolReceiptSink* sink) override {
        using Receipt = core::Result<tool::OperationReceipt>;
        if (async_ && !sink) return Receipt::failure({core::ErrorCode::InvalidArgument, "receipt sink required"});
        backend_.submitted.push_back(call);
        tool::OperationReceipt receipt;
        receipt.operation_id = call.operation_id;
        receipt.call_id = call.call_id;
        receipt.tool_id = call.tool_id;
        receipt.tool_version = call.tool_version;
        receipt.side_effect = core::SideEffectClass::ReadOnly;
        const auto sample = "reading-" + std::to_string(backend_.submitted.size());
        if (async_) {
            receipt.status = OpStatus::Accepted;
            backend_.completions.emplace_back([receipt, sink, sample](OpStatus status) mutable {
                receipt.status = status;
                receipt.backend_stopped_confirmed = status == OpStatus::Succeeded;
                if (status == OpStatus::Unknown) receipt.error = core::Error{core::ErrorCode::OutcomeUnknown, "lost contact"};
                else receipt.raw_output = sample;
                sink->on_receipt(std::move(receipt));
            });
        } else {
            receipt.status = OpStatus::Succeeded;
            receipt.backend_stopped_confirmed = true;
            receipt.raw_output = sample;
        }
        return Receipt::success(std::move(receipt));
    }
    void request_cancel(const core::OperationId& operation) noexcept override {
        backend_.cancellations.push_back(operation);
    }
private:
    Backend& backend_;
    bool async_;
};

class ReceiptLog final : public tool::IToolReceiptSink {
public:
    explicit ReceiptLog(const api::IAgentEngine& engine) : engine_(engine) {}
    std::map<core::OperationId, tool::ToolCall> operations;
    std::vector<tool::OperationReceipt> receipts;
    std::vector<core::Observation> audit;
    std::vector<model::Message> replies;
    void on_receipt(tool::OperationReceipt receipt) noexcept override {
        const auto found = operations.find(receipt.operation_id);
        CK_ASSERT_TRUE(found != operations.end());
        const auto& call = found->second;
        CK_ASSERT_EQ(receipt.call_id, call.call_id);
        const auto current = engine_.query_task(call.task_id);
        CK_ASSERT_TRUE(current.ok());
        const auto& task = current.value().task();
        const bool late = core::is_terminal(task.state) || task.goal_revision != call.goal_revision;
        audit.push_back({receipt.operation_id, call.task_id, call.goal_revision, call.step_id,
                         receipt.status, receipt.raw_output, receipt.error, receipt.evidence_artifacts, receipt.observed_at, late});
        if (!late && receipt.status == OpStatus::Succeeded) {
            const auto* text = receipt.raw_output.get_if<std::string>();
            CK_ASSERT_TRUE(text);
            replies.push_back({model::MessageRole::Tool, {model::TextPart{*text}}, {}, receipt.call_id});
        }
        receipts.push_back(std::move(receipt));
    }
private:
    const api::IAgentEngine& engine_;
};

class ParallelSamples final : public model::IModelProvider {
public:
    const model::InferenceCapabilities& capabilities() const noexcept override { return capabilities_; }
    core::Result<model::ModelResponse> infer(const model::ModelRequest& request) override {
        using Response = core::Result<model::ModelResponse>;
        if (!request.tools || request.tools->tools.empty()) return Response::failure({core::ErrorCode::InvalidArgument, "no tool"});
        auto response = model::ModelResponse::for_request(request);
        for (const auto* id : {"call-B", "call-A"}) {
            response.tool_calls.push_back({id, request.tools->tools.front().tool_id, core::Value::Object{}, "{}"});
        }
        response.finish_reason = model::FinishReason::ToolCalls;
        response.backend_stopped_confirmed = true;
        return Response::success(std::move(response));
    }
    core::Result<model::ModelResponse> infer_stream(const model::ModelRequest&, model::IStreamObserver&) override {
        return core::Result<model::ModelResponse>::failure({core::ErrorCode::ResourceUnavailable, "no streaming backend"});
    }
    void request_cancel(const model::ModelRequestId&) noexcept override {}
private:
    model::InferenceCapabilities capabilities_;
};

class BatchPolicy final : public decision::IDecisionPolicy {
public:
    core::Result<core::Decision> decide(const decision::DecisionInput& input) override {
        using Step = core::Result<core::Decision>;
        const auto& response = input.model_response;
        const auto& task = input.task.task();
        if (!response || response->finish_reason != model::FinishReason::ToolCalls || response->task_id != task.task_id ||
            response->goal_revision != task.goal_revision || response->tool_snapshot_version != input.tools.version()) {
            return Step::failure({core::ErrorCode::StaleDecision, "no current model proposals"});
        }
        core::BatchProposal batch;
        for (const auto& call : response->tool_calls) {
            batch.calls.emplace_back(core::ToolCallProposal{call.tool_id, call.arguments, response->tool_snapshot_version,
                                                           call.call_id, response->operation_id});
        }
        return Step::success({core::StepId{"act"}, task.goal_revision, task.plan_revision, {}, std::move(batch)});
    }
};

CK_TEST(Gate1, ParallelModelCallsKeepTheirIdentityThroughReverseDelivery) {
    for (const auto mode : modes) {
        TaskSession session(mode);
        Submission submission;
        const auto snapshot = session.snapshot();
        CK_EXPECT_EQ(snapshot.task().mode, mode);
        model::ModelRequest request;
        request.request_id = model::ModelRequestId{"request"};
        request.task_id = session.task.task_id;
        request.session_id = session.task.session_id;
        request.goal_revision = session.task.goal_revision;
        request.operation_id = core::OperationId{"inference-1"};
        request.step_id = core::StepId{"infer"};
        request.tools = submission.proposed.to_model_tool_set();
        request.trace.emplace();
        request.trace->trace_id = telemetry::TraceId{"trace"};
        request.trace->span_id = telemetry::SpanId{"infer"};
        request.trace->operation_id = request.operation_id;
        ParallelSamples provider;
        model::IModelProvider& model = provider;
        const auto response = model.infer(request);
        CK_ASSERT_TRUE(response.ok());
        BatchPolicy policy;
        decision::IDecisionPolicy& decisions = policy;
        const auto decision = decisions.decide({snapshot, response.value(), {}, {}, submission.proposed});
        CK_ASSERT_TRUE(decision.ok());
        const auto* batch = std::get_if<core::BatchProposal>(&decision.value().proposal);
        CK_ASSERT_TRUE(batch && batch->calls.size() == 2);
        Backend backend;
        SampleExecutor executor(backend, true);
        test::ReadyGuard guard;
        decision::ILifecycleHook hook;
        test::SamplePipeline pipeline(executor, guard, hook);
        ReceiptLog log(session.engine);
        for (const auto& entry : batch->calls) {
            const auto* proposal = std::get_if<core::ToolCallProposal>(&entry);
            CK_ASSERT_TRUE(proposal && proposal->model_call_id);
            CK_ASSERT_EQ(proposal->source_inference_operation_id, request.operation_id);
            CK_ASSERT_EQ(proposal->tool_snapshot_version, request.tools->tool_snapshot_version);
            auto call = submission.call(session.task, core::OperationId{"tool-" + std::to_string(log.operations.size())});
            call.step_id = decision.value().step_id;
            call.goal_revision = decision.value().based_on_goal_revision;
            call.tool_snapshot_version = *proposal->tool_snapshot_version;
            call.call_id = *proposal->model_call_id;
            call.tool_id = proposal->tool_id;
            call.arguments = proposal->arguments;
            call.trace = request.trace->child_span(telemetry::SpanId{call.operation_id.value}, submission.now);
            call.trace->step_id = call.step_id;
            call.trace->operation_id = call.operation_id;
            log.operations.emplace(call.operation_id, call);
            auto accepted = submission.invoke(pipeline, call, session, &log);
            CK_ASSERT_TRUE(accepted.ok() && accepted.value().receipt);
            CK_EXPECT_EQ(accepted.value().status, Invocation::Accepted);
            CK_EXPECT_EQ(accepted.value().receipt->call_id, call.call_id);
            CK_EXPECT_EQ(accepted.value().receipt->operation_id, call.operation_id);
        }
        CK_ASSERT_EQ(backend.submitted.size(), 2u);
        CK_EXPECT_EQ(backend.submitted[0].tool_id, backend.submitted[1].tool_id);
        CK_EXPECT_EQ(backend.submitted[0].arguments, backend.submitted[1].arguments);
        for (const auto& call : backend.submitted) {
            CK_ASSERT_TRUE(call.trace);
            CK_EXPECT_EQ(call.trace->trace_id, request.trace->trace_id);
            CK_EXPECT_EQ(call.trace->parent_span_id, request.trace->span_id);
            CK_EXPECT_EQ(call.trace->operation_id, call.operation_id);
        }
        CK_ASSERT_EQ(backend.completions.size(), 2u);
        backend.completions[1](OpStatus::Succeeded);
        backend.completions[0](OpStatus::Succeeded);
        CK_ASSERT_EQ(log.replies.size(), 2u);
        CK_EXPECT_EQ(log.replies[0].tool_call_id, response.value().tool_calls[1].call_id);
        CK_EXPECT_EQ(std::get<model::TextPart>(log.replies[0].content.front()).text, "reading-2");
        CK_EXPECT_EQ(log.replies[1].tool_call_id, response.value().tool_calls[0].call_id);
        CK_EXPECT_EQ(std::get<model::TextPart>(log.replies[1].content.front()).text, "reading-1");
    }
}

class ApprovalHook final : public decision::ILifecycleHook {
public:
    explicit ApprovalHook(const core::SteadyTimePoint& clock) : clock_(clock) {}
    decision::BeforeActionVerdict before_action(const core::TaskSnapshot&, const tool::ToolCall& call,
            const std::optional<tool::ConfirmationRecord>& confirmation) override {
        const auto fingerprint = test::sample_fingerprint(call);
        if (confirmation && fingerprint && confirmation->is_valid_for(call, *fingerprint, clock_)) return {};
        return {{tool::GuardVerdictKind::RequireConfirmation, "operator", "operator approval required",
                 core::ErrorCode::ConfirmationRequired, "Read the bound probe?"}, {}};
    }
private:
    const core::SteadyTimePoint& clock_;
};

CK_TEST(Gate1, ApprovalRoundTripRechecksTheLiveSubmissionBoundary) {
    for (const auto mode : modes) {
        TaskSession session(mode);
        Submission submission;
        const auto call = submission.call(session.task, core::OperationId{"read"});
        Backend backend;
        SampleExecutor executor(backend, false);
        test::ReadyGuard guard;
        ApprovalHook hook(submission.now);
        test::SamplePipeline pipeline(executor, guard, hook);

        const auto first = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(first.ok());
        CK_ASSERT_EQ(first.value().status, Invocation::ConfirmationRequired);
        CK_EXPECT_FALSE(first.value().receipt);
        CK_EXPECT_EQ(first.value().guard_outcome.kind, tool::GuardVerdictKind::RequireConfirmation);
        CK_ASSERT_TRUE(first.value().confirmation_prompt);
        const auto& pending = *first.value().confirmation_prompt;
        CK_EXPECT_EQ(pending.guard_name, "operator");
        CK_EXPECT_EQ(pending.prompt, "Read the bound probe?");
        CK_EXPECT_EQ(pending.arguments_fingerprint, test::sample_fingerprint(call));
        CK_EXPECT_EQ(pending.goal_revision, call.goal_revision);
        CK_EXPECT_EQ(pending.tool_snapshot_version, submission.proposed.version());

        const auto expires = submission.now + 10ms;
        api::IOutputObserver& runner_output = session.host;
        runner_output.on_directive(test::app::confirmation_prompt(session.task, call.operation_id,
                                                                 core::EventId{"prompt-1"}, pending.prompt));
        CK_ASSERT_EQ(session.output.size(), 2u);
        const auto& directive = session.output.back();
        const auto* payload = directive.payload.get_if<core::Value::Object>();
        CK_ASSERT_TRUE(payload && payload->count("prompt"));
        CK_EXPECT_EQ(payload->at("prompt"), core::Value{pending.prompt});
        auto reply = test::app::confirmation_reply(directive);
        CK_ASSERT_TRUE(reply);
        CK_EXPECT_EQ(reply->goal_revision, pending.goal_revision);
        CK_EXPECT_EQ(reply->operation_id, call.operation_id);
        reply->approved = true;
        CK_ASSERT_TRUE(session.engine.submit_confirmation(*reply).ok());
        CK_EXPECT_FALSE(session.engine.submit_confirmation(*reply).ok());
        const auto resumed = session.snapshot();
        const auto& facts = resumed.task().facts;
        CK_ASSERT_TRUE(facts.count("approved_by") && facts.count("approved"));
        const auto* principal = facts.at("approved_by").get_if<std::string>();
        const auto* approved = facts.at("approved").get_if<bool>();
        CK_ASSERT_TRUE(principal && approved);
        submission.confirmation = tool::ConfirmationRecord{call.tool_id, call.tool_version, pending.arguments_fingerprint,
                                                          pending.goal_revision, *principal, *approved, expires};

        submission.facts["ready"] = false;
        const auto unsafe = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(unsafe.ok() && unsafe.value().guard_outcome.deciding_guard);
        CK_EXPECT_EQ(unsafe.value().status, Invocation::Rejected);
        CK_EXPECT_EQ(unsafe.value().guard_outcome.deciding_guard->guard_name, "ready");
        CK_EXPECT_FALSE(unsafe.value().receipt || unsafe.value().confirmation_prompt);
        submission.facts["ready"] = true;
        submission.permissions.clear();
        const auto revoked = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(revoked.ok());
        CK_EXPECT_EQ(revoked.value().guard_outcome.error_code, core::ErrorCode::PermissionDenied);
        submission.permissions = {"view"};
        submission.current = sample_tools(9, "v2");
        const auto replaced = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(replaced.ok());
        CK_EXPECT_EQ(replaced.value().status, Invocation::Rejected);
        CK_EXPECT_EQ(replaced.value().guard_outcome.error_code, core::ErrorCode::VersionMismatch);
        submission.current = submission.proposed;
        auto rebound = call;
        rebound.host_bound_arguments["device"] = "probe-2";
        const auto changed = submission.invoke(pipeline, rebound, session);
        CK_ASSERT_TRUE(changed.ok() && changed.value().confirmation_prompt);
        CK_EXPECT_EQ(changed.value().status, Invocation::ConfirmationRequired);
        CK_EXPECT_NE(changed.value().confirmation_prompt->arguments_fingerprint, pending.arguments_fingerprint);
        CK_EXPECT_TRUE(backend.submitted.empty());
        const auto allowed = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(allowed.ok() && allowed.value().receipt);
        CK_EXPECT_EQ(allowed.value().status, Invocation::Executed);
        CK_EXPECT_EQ(allowed.value().receipt->status, OpStatus::Succeeded);
        CK_EXPECT_FALSE(allowed.value().confirmation_prompt);
        submission.now = expires;
        const auto expired = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(expired.ok());
        CK_EXPECT_EQ(expired.value().status, Invocation::ConfirmationRequired);
        CK_ASSERT_TRUE(session.engine.update_goal({call.task_id, {}, call.goal_revision}).ok());
        const auto stale = submission.invoke(pipeline, call, session);
        CK_ASSERT_TRUE(stale.ok());
        CK_EXPECT_EQ(stale.value().status, Invocation::Rejected);
        CK_EXPECT_EQ(stale.value().guard_outcome.error_code, core::ErrorCode::VersionMismatch);
        CK_EXPECT_EQ(backend.submitted.size(), 1u);
    }
}

CK_TEST(Gate1, AcceptedWorkDeliversLateEvidenceAfterCancellation) {
    for (const auto mode : modes) {
        for (const auto final_status : {OpStatus::Succeeded, OpStatus::Unknown}) {
            TaskSession session(mode);
            Submission submission;
            const auto call = submission.call(session.task, core::OperationId{"async-read"});
            Backend backend;
            SampleExecutor executor(backend, true);
            test::ReadyGuard guard;
            decision::ILifecycleHook hook;
            test::SamplePipeline pipeline(executor, guard, hook);
            ReceiptLog log(session.engine);
            log.operations.emplace(call.operation_id, call);
            const auto preflight = submission.invoke(pipeline, call, session);
            CK_ASSERT_TRUE(!preflight.ok());
            CK_EXPECT_TRUE(backend.submitted.empty());
            const auto accepted = submission.invoke(pipeline, call, session, &log);
            CK_ASSERT_TRUE(accepted.ok() && accepted.value().receipt);
            CK_EXPECT_EQ(accepted.value().status, Invocation::Accepted);
            CK_EXPECT_EQ(accepted.value().receipt->status, OpStatus::Accepted);
            CK_EXPECT_FALSE(accepted.value().receipt->backend_stopped_confirmed);
            CK_ASSERT_TRUE(session.engine.cancel_task(call.task_id, core::CancelReason::TimedOut).ok());
            tool::IToolExecutor& provider = executor;
            provider.request_cancel(call.operation_id);
            CK_ASSERT_EQ(backend.cancellations.size(), 1u);
            CK_EXPECT_EQ(backend.cancellations.front(), call.operation_id);
            CK_EXPECT_TRUE(log.audit.empty());
            const auto prior_output_count = session.output.size();
            CK_ASSERT_EQ(backend.completions.size(), 1u);
            backend.completions.front()(final_status);
            CK_ASSERT_EQ(log.audit.size(), 1u);
            CK_ASSERT_EQ(log.receipts.size(), 1u);
            CK_EXPECT_EQ(log.receipts.front().backend_stopped_confirmed, final_status == OpStatus::Succeeded);
            const auto& late = log.audit.front();
            CK_EXPECT_EQ(late.operation_id, call.operation_id);
            CK_EXPECT_EQ(late.step_id, call.step_id);
            CK_EXPECT_EQ(late.goal_revision, call.goal_revision);
            CK_EXPECT_EQ(late.status, final_status);
            CK_EXPECT_TRUE(late.is_late);
            if (final_status == OpStatus::Unknown) {
                CK_ASSERT_TRUE(late.error);
                CK_EXPECT_EQ(late.error->code, core::ErrorCode::OutcomeUnknown);
            } else {
                CK_EXPECT_EQ(late.output, core::Value{"reading-1"});
            }
            CK_EXPECT_TRUE(log.replies.empty());
            const auto terminal = session.snapshot();
            CK_EXPECT_EQ(terminal.task().state, core::TaskState::Cancelled);
            CK_EXPECT_EQ(terminal.task().cancel_reason, core::CancelReason::TimedOut);
            CK_EXPECT_EQ(session.output.size(), prior_output_count);
        }
    }
}

struct AdmissionLog final : resource::IAdmissionObserver {
    std::vector<resource::WorkloadId> notified;
    resource::AdmissionDecision final;
    void on_admission(const resource::WorkloadId& workload, resource::AdmissionDecision decision) noexcept override {
        notified.push_back(workload);
        final = std::move(decision);
    }
};

CK_TEST(Gate1, QueueWakeupCancellationAndPairBoundLeaseReconciliation) {
    using namespace resource;
    for (const auto mode : modes) {
        TaskSession session(mode);
        DeviceProfile profile;
        profile.profile_id = "single-slot";
        profile.memory_pools.push_back({PhysicalPoolId{"ram"}, MemoryDomain::HostRam, 64, 0, 0, 0, 0, 0});
        profile.queue_capacity = 1;
        profile.queue_timeout = 1s;
        test::SingleSlotManager fixture(std::move(profile));
        IResourceManager& manager = fixture;
        ResourceRequest request;
        request.task_id = session.task.task_id;
        request.pool_name = "ram";
        request.workload_id = WorkloadId{"first"};
        request.operation_id = core::OperationId{"active-op"};
        request.incremental_memory_bytes = 32;
        auto initial = manager.admit(request);
        CK_ASSERT_TRUE(initial.ok() && initial.value().lease);
        const LeaseId first = initial.value().lease->lease_id();
        const core::OperationId operation = initial.value().lease->operation_id();
        CK_EXPECT_EQ(operation, request.operation_id);

        request.workload_id = WorkloadId{"cancel-me"};
        request.operation_id = core::OperationId{"queued-op"};
        auto cancelled = std::make_shared<AdmissionLog>();
        auto queued = manager.admit(request, cancelled);
        CK_ASSERT_TRUE(queued.ok() && queued.value().queue_position == 0u);
        CK_EXPECT_EQ(queued.value().status, AdmissionStatus::Queued);
        CK_EXPECT_FALSE(queued.value().lease);
        manager.cancel_queued(request.workload_id);
        manager.cancel_queued(request.workload_id);
        CK_ASSERT_EQ(cancelled->notified.size(), 1u);
        CK_EXPECT_EQ(cancelled->notified.front(), request.workload_id);
        CK_ASSERT_TRUE(cancelled->final.rejection_error);
        CK_EXPECT_EQ(cancelled->final.status, AdmissionStatus::Rejected);
        CK_EXPECT_EQ(cancelled->final.rejection_error->code, core::ErrorCode::Cancelled);

        request.workload_id = WorkloadId{"wake-me"};
        request.operation_id = core::OperationId{"next-op"};
        request.incremental_memory_bytes = 24;
        auto awakened = std::make_shared<AdmissionLog>();
        queued = manager.admit(request, awakened);
        CK_ASSERT_TRUE(queued.ok() && queued.value().status == AdmissionStatus::Queued);
        initial.value().lease.reset();  // Abandon the handle without backend stop evidence.
        manager.confirm_backend_stopped(first, request.operation_id);
        manager.confirm_backend_stopped(LeaseId{"stale"}, operation);
        const auto held = manager.snapshot().pools.front();
        CK_EXPECT_EQ(held.queued_requests, 1u);
        CK_EXPECT_EQ(held.active_leases, 0u);
        CK_EXPECT_EQ(held.allocated_bytes, 32u);
        CK_EXPECT_EQ(held.unconfirmed_bytes, 32u);
        CK_EXPECT_TRUE(awakened->notified.empty());

        manager.confirm_backend_stopped(first, operation);
        manager.confirm_backend_stopped(first, operation);
        CK_ASSERT_EQ(awakened->notified.size(), 1u);
        CK_EXPECT_EQ(awakened->notified.front(), request.workload_id);
        CK_ASSERT_TRUE(awakened->final.status == AdmissionStatus::Granted && awakened->final.lease);
        CK_EXPECT_EQ(awakened->final.lease->operation_id(), request.operation_id);
        CK_EXPECT_NE(awakened->final.lease->lease_id(), first);
        const auto fresh = manager.snapshot().pools.front();
        CK_EXPECT_EQ(fresh.allocated_bytes, 24u);
        CK_EXPECT_EQ(fresh.unconfirmed_bytes, 0u);
        CK_EXPECT_EQ(fresh.queued_requests, 0u);
        awakened->final.lease->release_unused();
        awakened->final.lease->release_unused();
        CK_EXPECT_FALSE(awakened->final.lease->is_active());
        CK_EXPECT_EQ(manager.snapshot().pools.front().allocated_bytes, 0u);

        auto unused = manager.admit(request);
        CK_ASSERT_TRUE(unused.ok() && unused.value().lease);
        auto& lease = *unused.value().lease;
        manager.rollback_unused_lease(lease.lease_id(), operation);
        CK_EXPECT_EQ(manager.snapshot().pools.front().allocated_bytes, 24u);
        manager.rollback_unused_lease(lease.lease_id(), request.operation_id);
        manager.rollback_unused_lease(lease.lease_id(), request.operation_id);
        lease.release();
        CK_EXPECT_EQ(manager.snapshot().pools.front().allocated_bytes, 0u);
        CK_EXPECT_EQ(manager.snapshot().pools.front().unconfirmed_bytes, 0u);
    }
}
}  // namespace
