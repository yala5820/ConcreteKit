#include "counter_replay.hpp"
#include "ck_test.hpp"

#include <future>

namespace {
using namespace minimal;
using namespace concrete::core;
using namespace std::chrono_literals;

class Observer final : public api::IOutputObserver {
public:
    explicit Observer(api::IAgentEngine& engine) : engine_(engine) {}
    void on_directive(const OutputDirective& directive) override {
        // Query on the owning strand, before a different thread can resume it.
        if (directive.kind == OutputDirectiveKind::ConfirmationPrompt) {
            auto state = engine_.query_task(directive.task_id);
            if (state.ok()) prompt_state = state.value().task().state;
        }
        mailbox.on_directive(directive);
    }
    OutputMailbox mailbox;
    std::atomic<TaskState> prompt_state{TaskState::Pending};
private:
    api::IAgentEngine& engine_;
};

struct Scenario {
    LocalOperator principal;
    Result<std::unique_ptr<MinimalAgent>> agent;
    std::shared_ptr<Observer> observer;

    explicit Scenario(MinimalAgent::Replay replay, std::vector<decision::ILifecycleHook*> hooks = {})
        : agent(MinimalAgent::create(principal, std::move(replay), std::move(hooks))) {
        if (agent.ok()) observer = std::make_shared<Observer>(root().engine());
    }
    MinimalAgent& root() { return *agent.value(); }
    Result<api::SubmitTaskReceipt> start(std::string goal, std::optional<std::uint64_t> input_limit = {}) {
        api::SubmitTaskRequest request;
        request.session_id.value = "replay";
        request.goal.objective = std::move(goal);
        request.budget.steps = 12;
        request.budget.inferences = 3;
        request.budget.input_tokens = input_limit;
        return root().engine().submit_task(request, observer);
    }
    std::optional<OutputDirective> wait(const api::SubmitTaskReceipt& task, OutputDirectiveKind kind) {
        return observer->mailbox.wait(task.task_id, kind);
    }
    void check_finished(const api::SubmitTaskReceipt& task, TaskState expected,
                        std::optional<ErrorCode> rejection = {}) {
        CK_ASSERT_TRUE(wait(task, OutputDirectiveKind::TaskFinished));
        root().shutdown();
        auto result = root().engine().query_task(task.task_id);
        CK_ASSERT_TRUE(result.ok());
        const auto& state = result.value().task();
        CK_EXPECT_EQ(state.state, expected);
        if (rejection) {
            CK_ASSERT_TRUE(state.terminal_error);
            CK_EXPECT_EQ(state.terminal_error->code, *rejection);
            auto it = state.facts.find("loop.rejection");
            CK_ASSERT_TRUE(it != state.facts.end());
            const auto* obj = it->second.get_if<Value::Object>();
            CK_ASSERT_TRUE(obj && obj->count("code"));
            CK_EXPECT_EQ(obj->at("code"), Value{static_cast<int>(*rejection)});
        }
        auto ram = root().ram();
        CK_EXPECT_EQ(ram.allocated_bytes, 0u);
        CK_EXPECT_EQ(ram.unconfirmed_bytes, 0u);
        CK_EXPECT_EQ(ram.active_leases, 0u);
    }
};

class EvidenceHook final : public decision::ILifecycleHook {
public:
    decision::BeforeInferencePatch before_inference(const TaskSnapshot&, const model::ModelRequest&) override {
        model::Message message;
        message.content.emplace_back(model::TextPart{"Include the observed counter value."});
        return {{std::move(message)}, {}};
    }
    decision::AfterActionPatch after_action(const TaskSnapshot&, const tool::OperationReceipt& receipt,
                                           const std::optional<tool::ModelToolView>& view) override {
        receipts.push_back(receipt);
        views.push_back(view);
        return {};
    }
    std::vector<tool::OperationReceipt> receipts;
    std::vector<std::optional<tool::ModelToolView>> views;
};

const std::string* text_of(const model::Message& message) {
    if (message.content.size() != 1) return nullptr;
    auto* text = std::get_if<model::TextPart>(&message.content.front());
    return text ? &text->text : nullptr;
}

CK_TEST(MinimalAgent, ReadOnlyReplayLogsCorrelatedEvidenceAndStablePrefix) {
    EvidenceHook hook;
    Scenario s(counter_replay(false), {&hook});
    CK_ASSERT_TRUE(s.agent.ok());
    auto task = s.start("Read the counter.");
    CK_ASSERT_TRUE(task.ok());
    auto final = s.wait(task.value(), OutputDirectiveKind::FinalResponse);
    CK_ASSERT_TRUE(final);
    CK_EXPECT_EQ(final->payload, Value{"Counter read 7."});
    s.check_finished(task.value(), TaskState::Completed);
    CK_EXPECT_EQ(s.root().reads(), 1);
    CK_ASSERT_EQ(hook.receipts.size(), 1u);
    CK_ASSERT_EQ(hook.views.size(), 1u);
    CK_ASSERT_TRUE(hook.views.front());
    const auto& receipt = hook.receipts.front();
    CK_EXPECT_TRUE(receipt.backend_stopped_confirmed);
    CK_EXPECT_EQ(receipt.raw_output, Value{7});
    CK_EXPECT_EQ(hook.views.front()->rendered_content, "Succeeded: 7");

    auto trail = s.root().log().read({task.value().session_id, {}, task.value().task_id});
    CK_ASSERT_TRUE(trail.ok());
    const auto& events = trail.value();
    CK_ASSERT_EQ(events.size(), 4u);
    using Kind = session::SessionEventKind;
    CK_EXPECT_EQ(events[0].kind, Kind::UserMessage);
    CK_EXPECT_EQ(events[0].content, Value{"Read the counter."});
    CK_EXPECT_EQ(events[1].kind, Kind::ToolProposal);
    CK_EXPECT_EQ(events[2].kind, Kind::ToolReceipt);
    CK_EXPECT_EQ(events[3].kind, Kind::AssistantMessage);
    CK_EXPECT_EQ(events[3].content, final->payload);
    CK_EXPECT_EQ(events[2].operation_id, receipt.operation_id);
    for (std::size_t i = 0; i < events.size(); ++i) {
        CK_EXPECT_EQ(events[i].sequence_no.value(), i + 1);
        CK_EXPECT_EQ(events[i].goal_revision, task.value().goal_revision);
        CK_EXPECT_EQ(events[i].task_id, task.value().task_id);
    }

    auto requests = s.root().requests();
    CK_ASSERT_EQ(requests.size(), 2u);
    CK_EXPECT_EQ(events[1].operation_id, requests[0].operation_id);
    CK_EXPECT_EQ(events[3].operation_id, requests[1].operation_id);
    CK_EXPECT_NE(requests[0].operation_id, requests[1].operation_id);
    // The built prefix and ordered model-facing tool bindings are stable while
    // the second suffix includes the first call and its rendered observation.
    for (const auto& input : requests) {
        CK_ASSERT_TRUE(input.tools && input.tools->tools.size() == 2u);
        CK_EXPECT_EQ(input.model_profile_id, "replay");
        CK_EXPECT_EQ(input.tools->tools[0].tool_id, "read_counter");
        CK_EXPECT_EQ(input.tools->tools[1].tool_id, "increment_counter");
        CK_ASSERT_TRUE(!input.messages.empty());
        CK_EXPECT_EQ(input.messages.front().role, model::MessageRole::System);
        CK_ASSERT_TRUE(text_of(input.messages.front()) && text_of(input.messages.back()));
        CK_EXPECT_EQ(*text_of(input.messages.back()), "Include the observed counter value.");
    }
    CK_EXPECT_EQ(*text_of(requests[0].messages.front()), "Use the counter tools and report their results.");
    CK_EXPECT_EQ(*text_of(requests[0].messages.front()), *text_of(requests[1].messages.front()));
    CK_EXPECT_EQ(requests[0].tools->tool_snapshot_version, requests[1].tools->tool_snapshot_version);
    CK_EXPECT_FALSE(observed_counter(requests[0], "reading"));
    CK_EXPECT_EQ(observed_counter(requests[1], "reading"), 7);
    CK_EXPECT_TRUE(requests[1].messages.size() > requests[0].messages.size());
}

CK_TEST(MinimalAgent, OnlyTheAuthenticatedBoundApprovalCanSubmitTheIncrement) {
    EvidenceHook hook;
    Scenario s(counter_replay(true), {&hook});
    CK_ASSERT_TRUE(s.agent.ok());
    auto task = s.start("Read and increment once.");
    CK_ASSERT_TRUE(task.ok());
    auto prompt = s.wait(task.value(), OutputDirectiveKind::ConfirmationPrompt);
    CK_ASSERT_TRUE(prompt);
    CK_EXPECT_EQ(s.observer->prompt_state.load(), TaskState::Waiting);
    CK_EXPECT_EQ(s.root().counter(), 7);
    auto& engine = s.root().engine();
    LocalOperator other_principal;
    auto denied = other_principal.submit(engine, *prompt, task.value().goal_revision, true);
    CK_ASSERT_TRUE(!denied.ok());
    CK_EXPECT_EQ(denied.error().code, ErrorCode::Unauthorized);

    auto altered = *prompt;
    auto* payload = altered.payload.get_if<Value::Object>();
    CK_ASSERT_TRUE(payload);
    auto different_binding = *payload;
    different_binding["arguments_fingerprint"] = "different action";
    altered.payload = std::move(different_binding);
    auto mismatch = s.principal.submit(engine, altered, task.value().goal_revision, true);
    CK_ASSERT_TRUE(!mismatch.ok());
    CK_EXPECT_EQ(mismatch.error().code, ErrorCode::GuardRejected);
    CK_EXPECT_EQ(s.root().counter(), 7);

    CK_ASSERT_TRUE(s.principal.submit(engine, *prompt, task.value().goal_revision, true).ok());
    auto final = s.wait(task.value(), OutputDirectiveKind::FinalResponse);
    CK_ASSERT_TRUE(final);
    CK_EXPECT_EQ(final->payload, Value{"Counter read 7 and incremented to 8."});
    s.check_finished(task.value(), TaskState::Completed);
    CK_EXPECT_EQ(s.root().counter(), 8);
    CK_ASSERT_EQ(hook.receipts.size(), 2u);
    CK_EXPECT_EQ(hook.receipts[1].operation_id, prompt->operation_id);
    CK_EXPECT_EQ(hook.receipts[1].side_effect, SideEffectClass::NonIdempotent);
    CK_EXPECT_EQ(hook.receipts[1].raw_output, Value{8});
    CK_ASSERT_TRUE(hook.views[1]);
    CK_EXPECT_EQ(hook.views[1]->rendered_content, "Succeeded: 8");

    auto trail = s.root().log().read({task.value().session_id, {}, task.value().task_id});
    CK_ASSERT_TRUE(trail.ok());
    std::vector<session::SessionEventKind> increment_events;
    for (const auto& event : trail.value()) {
        if (event.operation_id == prompt->operation_id) increment_events.push_back(event.kind);
    }
    const std::vector<session::SessionEventKind> expected{session::SessionEventKind::SystemNotice,
        session::SessionEventKind::ObservationNote, session::SessionEventKind::ToolReceipt};
    CK_EXPECT_EQ(increment_events, expected);
}

CK_TEST(MinimalAgent, PermissionRevokedWhileWaitingIsRecheckedAtSubmission) {
    Scenario s(counter_replay(true));
    CK_ASSERT_TRUE(s.agent.ok());
    auto task = s.start("Increment after approval.");
    CK_ASSERT_TRUE(task.ok());
    auto prompt = s.wait(task.value(), OutputDirectiveKind::ConfirmationPrompt);
    CK_ASSERT_TRUE(prompt);
    s.root().set_tool_access({"counter.read"}, true);
    CK_ASSERT_TRUE(s.principal.submit(s.root().engine(), *prompt, task.value().goal_revision, true).ok());
    s.check_finished(task.value(), TaskState::Failed, ErrorCode::PermissionDenied);
    CK_EXPECT_EQ(s.root().counter(), 7);
    CK_EXPECT_EQ(s.root().requests().size(), 2u);
}

CK_TEST(MinimalAgent, EnvironmentVetoOverridesPermissionBeforeExecution) {
    Scenario s(counter_replay(false));
    CK_ASSERT_TRUE(s.agent.ok());
    s.root().set_tool_access({"counter.read", "counter.write"}, false);
    auto task = s.start("Read even if the counter is unavailable.");
    CK_ASSERT_TRUE(task.ok());
    s.check_finished(task.value(), TaskState::Failed, ErrorCode::GuardRejected);
    CK_EXPECT_EQ(s.root().reads(), 0);
    auto trail = s.root().log().read({task.value().session_id, {}, task.value().task_id});
    CK_ASSERT_TRUE(trail.ok() && !trail.value().empty());
    CK_EXPECT_EQ(trail.value().back().kind, session::SessionEventKind::ErrorRecord);
}

CK_TEST(MinimalAgent, CancellationWhileWaitingRetiresThePrompt) {
    Scenario s(counter_replay(true));
    CK_ASSERT_TRUE(s.agent.ok());
    auto task = s.start("Increment with approval.");
    CK_ASSERT_TRUE(task.ok());
    auto prompt = s.wait(task.value(), OutputDirectiveKind::ConfirmationPrompt);
    CK_ASSERT_TRUE(prompt);
    CK_ASSERT_TRUE(s.root().engine().cancel_task(task.value().task_id).ok());
    s.check_finished(task.value(), TaskState::Cancelled);
    CK_EXPECT_FALSE(s.principal.submit(s.root().engine(), *prompt, task.value().goal_revision, true).ok());
    CK_EXPECT_EQ(s.root().counter(), 7);
}

CK_TEST(MinimalAgent, CancelInFlightInferenceDrainsBackendBeforeReleasingRam) {
    std::promise<void> entered, release;
    auto resume = release.get_future();
    std::atomic<bool> saw_cancel{false};
    Scenario s([&](const model::ModelRequest& request) {
        entered.set_value();
        // A bounded fake backend barrier permits deterministic cancellation
        // and still lets the fixture shut down on assertion failure.
        resume.wait_for(5s);
        saw_cancel = request.cancel_token.is_cancelled();
        modules::model::ReplayTurn turn;
        turn.backend_stopped_confirmed = true;
        return turn;
    });
    CK_ASSERT_TRUE(s.agent.ok());
    auto task = s.start("Read a slow counter.");
    CK_ASSERT_TRUE(task.ok());
    CK_ASSERT_EQ(entered.get_future().wait_for(5s), std::future_status::ready);
    CK_EXPECT_TRUE(s.root().ram().allocated_bytes > 0);
    CK_ASSERT_TRUE(s.root().engine().cancel_task(task.value().task_id).ok());
    CK_ASSERT_TRUE(s.wait(task.value(), OutputDirectiveKind::TaskFinished));
    CK_EXPECT_TRUE(s.root().ram().allocated_bytes > 0);
    release.set_value();
    s.check_finished(task.value(), TaskState::Cancelled);
    CK_EXPECT_TRUE(saw_cancel.load());
    CK_EXPECT_EQ(s.root().reads(), 0);
}

CK_TEST(MinimalAgent, HookMessagesMustFitBeforeInferenceCanBeSubmitted) {
    class LargePatch final : public decision::ILifecycleHook {
        decision::BeforeInferencePatch before_inference(const TaskSnapshot&, const model::ModelRequest&) override {
            model::Message extra;
            extra.content.emplace_back(model::TextPart{std::string(8192, 'x')});
            return {{std::move(extra)}, {}};
        }
    } patch;
    Scenario s(counter_replay(false), {&patch});
    CK_ASSERT_TRUE(s.agent.ok());
    auto task = s.start("Read.", 1024);
    CK_ASSERT_TRUE(task.ok());
    s.check_finished(task.value(), TaskState::Failed, ErrorCode::BudgetExhausted);
    CK_EXPECT_TRUE(s.root().requests().empty());
}
}  // namespace
