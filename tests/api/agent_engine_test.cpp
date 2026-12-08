#include <concrete/api/agent_engine.hpp>

#include "ck_test.hpp"
#include "sample_engine.hpp"

#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

using namespace concrete::api;
namespace core = concrete::core;

using namespace concrete::test::app;

CK_TEST(AgentEngine, ReadinessSeparatesIntakeFromModelAndService) {
    static_assert(std::has_virtual_destructor_v<IAgentEngine> && std::has_virtual_destructor_v<IOutputObserver>);
    for (const auto state : {ReadinessState::Uninitialized, ReadinessState::CoreReady, ReadinessState::ModelReady,
                             ReadinessState::ServiceReady, ReadinessState::Stopping, ReadinessState::Stopped}) {
        EngineStub fixture;
        IAgentEngine& engine = fixture;
        fixture.state = state;
        CK_EXPECT_EQ(engine.readiness(), state);
        SubmitTaskRequest request;
        request.session_id = core::SessionId{"session"};
        request.goal.objective = "inspect";
        CK_EXPECT_FALSE(request.allow_cloud_upload);
        const auto receipt = engine.submit_task(request);
        const bool intake = state == ReadinessState::CoreReady || state == ReadinessState::ModelReady || state == ReadinessState::ServiceReady;
        CK_ASSERT_EQ(receipt.ok(), intake);
        if (intake) CK_EXPECT_EQ(receipt.value().session_id, request.session_id);
        else CK_EXPECT_EQ(receipt.error().code, core::ErrorCode::ResourceUnavailable);
    }
}

CK_TEST(AgentEngine, GoalRevisionIsAtomicAndSnapshotsAreDetached) {
    EngineStub fixture;
    fixture.state = ReadinessState::CoreReady;
    IAgentEngine& engine = fixture;
    SubmitTaskRequest request;
    request.session_id = core::SessionId{"s"};
    request.goal.objective = "old";
    request.requested_mode = core::ExecutionMode::Pipeline;
    request.allow_cloud_upload = true;
    const auto accepted = engine.submit_task(request);
    CK_ASSERT_TRUE(accepted.ok());
    const auto& id = accepted.value().task_id;
    CK_EXPECT_FALSE(engine.query_task(core::TaskId{"missing"}).ok());
    const auto snapshot = engine.query_task(id);
    CK_ASSERT_TRUE(snapshot.ok());
    CK_EXPECT_TRUE(snapshot.value().task().allow_cloud_upload);
    CK_EXPECT_EQ(snapshot.value().task().mode, core::ExecutionMode::Pipeline);
    UpdateGoalRequest update{id, {"new", {}, {}}, accepted.value().goal_revision};
    const auto revised = engine.update_goal(update);
    CK_ASSERT_TRUE(revised.ok());
    CK_EXPECT_EQ(revised.value(), core::GoalRevision{2});
    update.goal.objective = "stale overwrite";
    const auto stale = engine.update_goal(update);
    CK_ASSERT_TRUE(!stale.ok());
    CK_EXPECT_EQ(stale.error().code, core::ErrorCode::VersionMismatch);
    const auto latest = engine.query_task(id);
    CK_ASSERT_TRUE(latest.ok());
    CK_EXPECT_EQ(latest.value().task().goal.objective, "new");
    CK_EXPECT_EQ(latest.value().task().goal_revision, revised.value());
    CK_EXPECT_EQ(snapshot.value().task().goal.objective, "old");
    update.expected_goal_revision.reset();
    CK_EXPECT_EQ(engine.update_goal(update).value(), core::GoalRevision{3});
}

CK_TEST(AgentEngine, ObserverLifetimeAndCorrelatedConfirmation) {
    std::vector<core::OutputDirective> directives;
    EngineStub fixture;
    fixture.state = ReadinessState::ServiceReady;
    IAgentEngine& engine = fixture;
    SubmitTaskRequest request;
    request.session_id = core::SessionId{"s"};
    auto observer = std::make_shared<Recorder>(directives);
    std::weak_ptr<IOutputObserver> retained = observer;
    const auto accepted = engine.submit_task(request, observer);
    CK_ASSERT_TRUE(accepted.ok());
    observer.reset();
    CK_EXPECT_FALSE(retained.expired());
    const auto& id = accepted.value().task_id;
    CK_ASSERT_TRUE(engine.suspend_task(id).ok());
    const auto paused = engine.query_task(id).value();
    CK_EXPECT_EQ(paused.task().state, core::TaskState::Suspended);
    CK_ASSERT_TRUE(engine.resume_task(id).ok());
    IOutputObserver& runner_output = fixture;
    auto send_prompt = [&](const std::string& id, core::GoalRevision revision) {
        auto task = accepted.value();
        task.goal_revision = revision;
        runner_output.on_directive(confirmation_prompt(task, core::OperationId{"op"}, core::EventId{id}, "Approve?"));
    };
    send_prompt("prompt-1", accepted.value().goal_revision);
    CK_ASSERT_EQ(directives.size(), 2u);
    const auto& prompt = directives.back();
    CK_ASSERT_EQ(prompt.kind, core::OutputDirectiveKind::ConfirmationPrompt);
    CK_ASSERT_TRUE(prompt.operation_id);
    const auto decoded = confirmation_reply(prompt);
    CK_ASSERT_TRUE(decoded);
    auto reply = *decoded;
    CK_EXPECT_FALSE(reply.approved);
    CK_ASSERT_TRUE(engine.submit_user_input(id, "yes").ok());
    auto waiting = engine.query_task(id).value();
    CK_EXPECT_EQ(waiting.task().state, core::TaskState::Waiting);
    CK_EXPECT_EQ(waiting.task().facts.at("input"), core::Value{"yes"});
    auto wrong = reply;
    wrong.operation_id = core::OperationId{"other"};
    CK_EXPECT_FALSE(engine.submit_confirmation(wrong).ok());
    CK_ASSERT_TRUE(engine.submit_confirmation(reply).ok());
    auto denied = engine.query_task(id).value();
    CK_EXPECT_EQ(denied.task().facts.at("approved"), core::Value{false});

    send_prompt("prompt-2", accepted.value().goal_revision);
    reply.approved = true;
    CK_EXPECT_FALSE(engine.submit_confirmation(reply).ok());  // Previous prompt, same operation.
    reply.prompt_id = core::EventId{"prompt-2"};
    auto revised = engine.update_goal({id, {"updated", {}, {}}, reply.goal_revision});
    CK_ASSERT_TRUE(revised.ok());
    const auto stale = engine.submit_confirmation(reply);
    CK_ASSERT_TRUE(!stale.ok());
    CK_EXPECT_EQ(stale.error().code, core::ErrorCode::VersionMismatch);
    send_prompt("prompt-3", revised.value());
    reply.prompt_id = core::EventId{"prompt-3"};
    reply.goal_revision = revised.value();
    CK_ASSERT_TRUE(engine.submit_confirmation(reply).ok());
    auto approved = engine.query_task(id).value();
    CK_EXPECT_EQ(approved.task().facts.at("approved"), core::Value{true});
    CK_ASSERT_TRUE(engine.cancel_task(id).ok());
    auto cancelled = engine.query_task(id).value();
    CK_EXPECT_EQ(cancelled.task().cancel_reason, core::CancelReason::UserRequested);
    CK_EXPECT_EQ(cancelled.task().state, core::TaskState::Cancelled);
    CK_EXPECT_FALSE(engine.resume_task(id).ok());
    CK_EXPECT_FALSE(engine.submit_confirmation(reply).ok());
    CK_EXPECT_EQ(directives.back().kind, core::OutputDirectiveKind::TaskFinished);
    CK_EXPECT_EQ(directives.back().session_id, request.session_id);
    CK_EXPECT_TRUE(retained.expired());
}
