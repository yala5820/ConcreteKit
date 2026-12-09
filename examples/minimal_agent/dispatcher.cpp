#include "dispatcher.hpp"

#include <algorithm>
#include <iterator>
#include <limits>

namespace minimal {
using namespace concrete::core;
using runtime::DispatchOutcome;
using runtime::DispatchRequest;
using runtime::DispatchStatus;
using session::SessionEventKind;

namespace {
DispatchOutcome reject(Error error) {
    DispatchOutcome outcome;
    outcome.rejection_error = std::move(error);
    return outcome;
}

DispatchOutcome accepted() {
    DispatchOutcome outcome;
    outcome.status = DispatchStatus::Accepted;
    return outcome;
}

OperationStatus status_of(const std::optional<Error>& error) {
    if (!error) return OperationStatus::Succeeded;
    if (error->code == ErrorCode::Cancelled) return OperationStatus::Cancelled;
    if (error->code == ErrorCode::Timeout) return OperationStatus::TimedOut;
    return OperationStatus::Failed;
}
}  // namespace

Dispatcher::Dispatcher(tool::ToolSnapshot catalog, runtime::TaskScheduler& scheduler, runtime::IExecutor& worker,
    modules::session::AppendOnlySessionEventLog& log, modules::context::DefaultContextBuilder& context,
    const modules::context::ITokenEstimator& estimator, const model::IModelRouter& router,
    modules::model::InferenceService& inference, modules::tools::ToolPipeline& pipeline,
    const modules::tools::IToolResultRenderer& renderer)
    : catalog_(std::move(catalog)), scheduler_(scheduler), worker_(worker), log_(log), context_(context),
      estimator_(estimator), router_(router), inference_(inference), pipeline_(pipeline), renderer_(renderer) {}

void Dispatcher::Delivery::post(Observation observation, runtime::DispatchDetails details) const {
    evidence->publish(observation.status, std::move(details));
    Event event;
    event.kind = EventKind::OperationCompleted;
    event.source = EventSource::Backend;
    event.task_id = operation.task_id;
    event.session_id = session;
    event.operation_id = operation.operation_id;
    event.occurred_at = observation.observed_at;
    event.payload = std::move(observation);
    sink.post_event(std::move(event));
}

Result<session::SessionEventSequence> Dispatcher::append(const Delivery& delivery, SessionEventKind kind, Value content) {
    const auto& op = delivery.operation;
    session::SessionEvent event;
    event.event_id.value = "event/" + std::to_string(++event_sequence_);
    event.session_id = delivery.session;
    event.task_id = op.task_id;
    event.goal_revision = op.goal_revision;
    event.step_id = op.step_id;
    event.operation_id = op.operation_id;
    event.kind = kind;
    event.content = std::move(content);
    event.occurred_at = std::chrono::system_clock::now();
    return log_.append(std::move(event));
}

DispatchOutcome Dispatcher::dispatch(const DispatchRequest& request, runtime::IEventSink& sink) {
    Delivery delivery{request.operation, request.task.task().session_id, request.evidence, sink};
    if (std::holds_alternative<InferProposal>(request.proposal)) return infer(request, delivery);
    if (std::holds_alternative<ToolCallProposal>(request.proposal)) return invoke(request, delivery);
    return reject({ErrorCode::InvalidArgument, "Unsupported proposal in counter agent"});
}

DispatchOutcome Dispatcher::infer(const DispatchRequest& request, const Delivery& delivery) {
    if (!request.model_request || !request.active_tools)
        return reject({ErrorCode::InvalidArgument, "Missing inference inputs"});
    auto input = *request.model_request;
    const auto& task = request.task.task();
    const auto& proposal = std::get<InferProposal>(request.proposal);
    model::RoutingContext routing;
    routing.task_id = task.task_id;
    routing.goal_revision = task.goal_revision;
    routing.priority = task.priority;
    routing.deadline = input.deadline;
    routing.requires_tools = !request.active_tools->tools().empty();
    routing.output_constraint = input.output_constraint;
    auto route = router_.route(routing);
    if (!route.ok()) return reject(route.error());
    const auto* caps = inference_.capabilities(route.value().model_profile_id);
    if (!caps || caps->location != model::DeploymentLocation::OnDevice)
        return reject({ErrorCode::PermissionDenied, "This replay requires an on-device model"});
    for (const auto& required : request.required_output_constraints) {
        const auto& selected = input.output_constraint;
        if (!selected.required || required.mode != selected.mode || required.schema != selected.schema ||
            required.grammar != selected.grammar || !model::is_supported(required.mode_support(caps->structured_output)))
            return reject({ErrorCode::GuardRejected, "Conflicting or unsupported required inference constraint"});
    }

    session::SessionQuery query{delivery.session, {}, task.task_id, std::numeric_limits<std::size_t>::max()};
    auto history = log_.read(query);
    if (!history.ok()) return reject(history.error());
    const auto has_goal = [&](const session::SessionEvent& event) {
        return event.kind == SessionEventKind::UserMessage && event.goal_revision == task.goal_revision;
    };
    if (std::none_of(history.value().begin(), history.value().end(), has_goal)) {
        auto logged = append(delivery, SessionEventKind::UserMessage, task.goal.objective);
        if (!logged.ok()) return reject(logged.error());
        history = log_.read(query);
        if (!history.ok()) return reject(history.error());
    }

    // Reserve room for the exact LoopCore messages (including hook additions)
    // before truncating history. The first stable message stays at the front.
    auto ceiling = std::min(input.max_input_tokens.value_or(UINT64_MAX), route.value().max_input_tokens.value_or(UINT64_MAX));
    const auto output = std::min(input.sampling.max_output_tokens.value_or(UINT64_MAX), caps->max_output_tokens.value_or(0));
    if (caps->context_window_tokens)
        ceiling = std::min(ceiling, *caps->context_window_tokens - std::min(*caps->context_window_tokens, output));
    for (const auto& message : input.messages) {
        const auto tokens = estimator_.estimate_message(message);
        if (tokens > ceiling) return reject({ErrorCode::BudgetExhausted, "Inference messages exceed input budget"});
        ceiling -= tokens;
    }
    context::ContextBuildRequest build{request.task};
    build.capabilities = *caps;
    build.tools = *request.active_tools;
    build.location = caps->location;
    build.max_input_tokens = ceiling;
    build.session_events = std::move(history).value();
    build.context_requirements = proposal.context_requirements;
    build.output_constraint = input.output_constraint;
    auto built = context_.build(build);
    if (!built.ok()) return reject(built.error());
    auto& messages = built.value().messages;
    messages.insert(messages.end(), std::make_move_iterator(input.messages.begin()), std::make_move_iterator(input.messages.end()));
    input.messages = std::move(messages);
    input.tools = std::move(built.value().tools);
    input.cache_hint = std::move(built.value().cache_hint);
    input.allow_cloud_upload = false;
    input.model_profile_id = route.value().model_profile_id;

    if (!worker_.post([this, input = std::move(input), route = std::move(route).value(), delivery] {
        auto result = inference_.infer_routed(input, route);
        auto response = result.ok() ? std::move(result).value() : model::ModelResponse::for_request(input);
        if (!result.ok()) {
            response.error = result.error();
            response.finish_reason = model::FinishReason::Error;
        }
        if (response.error) {
            (void)append(delivery, SessionEventKind::ErrorRecord, response.error->message);
        } else {
            if (!response.text.empty() || response.tool_calls.empty())
                (void)append(delivery, SessionEventKind::AssistantMessage, response.text);
            for (const auto& call : response.tool_calls)
                (void)append(delivery, SessionEventKind::ToolProposal, Value::Object{{"call_id", call.call_id},
                    {"tool_id", call.tool_id}, {"arguments", call.arguments}, {"raw_arguments", call.raw_arguments}});
        }
        Observation obs{input.operation_id, input.task_id, input.goal_revision, input.step_id,
                        status_of(response.error), response.text, response.error, {}, std::chrono::system_clock::now()};
        delivery.post(std::move(obs), {std::nullopt, std::move(response)});
    })) return reject({ErrorCode::ResourceUnavailable, "Inference worker is closed"});
    return accepted();
}

void Dispatcher::set_access(std::vector<std::string> permissions, bool ready) {
    std::lock_guard<std::mutex> lock(mutex_);
    permissions_ = std::move(permissions);
    facts_["ready"] = ready;
}

DispatchOutcome Dispatcher::invoke(const DispatchRequest& request, const Delivery& delivery) {
    if (!request.tool_call || !request.active_tools)
        return reject({ErrorCode::InvalidArgument, "Missing proposed tool binding"});
    const auto& call = *request.tool_call;  // Carries the registered operation's cancel token.
    auto live = scheduler_.query_task(call.task_id);
    if (!live.ok()) return reject(live.error());
    auto tools = snapshot(live.value());
    auto flight = std::make_shared<ToolFlight>(ToolFlight{delivery, call});
    std::vector<std::string> permissions;
    Value::Object facts;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        permissions = permissions_;
        facts = facts_;
        // An executor can deliver its terminal receipt before invoke returns.
        flights_.emplace(call.operation_id, flight);
    }
    tool::SubmissionContext submission{live.value(), tools, permissions, facts, request.confirmation,
                                       std::chrono::steady_clock::now()};
    auto invoked = pipeline_.invoke(call, *request.active_tools, submission, this);
    using Invocation = tool::ToolInvocationStatus;
    const bool expect_receipts = invoked.ok() && (invoked.value().status == Invocation::Accepted ||
        (invoked.value().status == Invocation::Executed && !invoked.value().receipt->backend_stopped_confirmed));
    if (!expect_receipts) {
        std::lock_guard<std::mutex> lock(mutex_);
        flights_.erase(call.operation_id);
    }
    if (!invoked.ok()) {
        (void)append(delivery, SessionEventKind::ErrorRecord, invoked.error().message);
        return reject(invoked.error());
    }
    auto result = std::move(invoked).value();
    const auto guard_outcome = result.guard_outcome;
    DispatchOutcome outcome;
    switch (result.status) {
    case Invocation::Executed:
        finish_tool(*flight, std::move(result));
        outcome = accepted();
        break;
    case Invocation::Accepted:
        (void)append(delivery, SessionEventKind::ObservationNote, Value::Object{
            {"call_id", call.call_id}, {"status", "Accepted"}, {"tool_id", call.tool_id}});
        outcome.tool_result = std::move(result);
        outcome.status = DispatchStatus::Accepted;
        break;
    case Invocation::ConfirmationRequired:
        if (!result.confirmation_prompt || result.confirmation_prompt->arguments_fingerprint != runtime::confirmation_fingerprint(call))
            return reject({ErrorCode::VersionMismatch, "Prompt does not match the final tool binding"});
        outcome.status = DispatchStatus::ConfirmationRequired;
        outcome.confirmation_prompt = result.confirmation_prompt;
        (void)append(delivery, SessionEventKind::SystemNotice, result.confirmation_prompt->prompt);
        outcome.tool_result = std::move(result);
        break;
    case Invocation::Rejected: {
        const auto& guard = result.guard_outcome;
        auto message = guard.deciding_guard ? guard.deciding_guard->reason : "Tool permission denied";
        outcome = reject({guard.error_code, message});
        (void)append(delivery, SessionEventKind::ErrorRecord, Value::Object{
            {"call_id", call.call_id}, {"code", static_cast<int>(guard.error_code)}, {"message", message}});
        outcome.tool_result = std::move(result);
        break;
    }
    }
    if (expect_receipts) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            flight->authorization = guard_outcome;
        }
        drain_receipts(flight);
    }
    return outcome;
}

void Dispatcher::on_receipt(tool::OperationReceipt receipt) noexcept {
    std::shared_ptr<ToolFlight> flight;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = flights_.find(receipt.operation_id);
        if (it == flights_.end() || !is_terminal(receipt.status)) return;
        flight = it->second;
        if (receipt.call_id != flight->call.call_id || receipt.tool_id != flight->call.tool_id ||
            receipt.tool_version != flight->call.tool_version) return;
        flight->pending.push_back(std::move(receipt));
    }
    drain_receipts(flight);
}

void Dispatcher::drain_receipts(const std::shared_ptr<ToolFlight>& flight) {
    std::unique_lock<std::mutex> lock(mutex_);
    // Acceptance must be recorded first, even if execute called the sink inline.
    if (!flight->authorization || flight->draining) return;
    flight->draining = true;
    while (!flight->pending.empty()) {
        auto receipt = std::move(flight->pending.front());
        flight->pending.pop_front();
        if (receipt.backend_stopped_confirmed) flights_.erase(receipt.operation_id);
        lock.unlock();
        auto view = renderer_.render(flight->call, receipt);
        finish_tool(*flight, {tool::ToolInvocationStatus::Executed, *flight->authorization,
                              {}, std::move(receipt), std::move(view)});
        lock.lock();
    }
    flight->draining = false;
}

void Dispatcher::finish_tool(const ToolFlight& flight, tool::ToolExecutionResult result) {
    const auto& receipt = *result.receipt;
    const auto& call = flight.call;
    // Only the rendered view enters the model transcript. The tracker and
    // after_action hooks receive the original authoritative output and evidence.
    (void)append(flight.delivery, SessionEventKind::ToolReceipt, Value::Object{
        {"call_id", call.call_id}, {"tool_id", call.tool_id}, {"content", result.model_view->rendered_content}});
    Observation obs{receipt.operation_id, call.task_id, call.goal_revision, call.step_id, receipt.status,
                    receipt.raw_output, receipt.error, receipt.evidence_artifacts, receipt.observed_at};
    flight.delivery.post(std::move(obs), {std::move(result), std::nullopt});
}

void Dispatcher::cancel_operation(const OperationId& id) noexcept {
    inference_.request_cancel(model::ModelRequestId{id.value});
    pipeline_.request_cancel(id);
}
}  // namespace minimal
