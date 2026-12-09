#include <concrete/modules/decision/react_decision_policy.hpp>
#include <concrete/modules/decision/completion_validators.hpp>
#include "ck_test.hpp"

#include <atomic>
#include <thread>

using namespace concrete;
using namespace concrete::modules::decision;
namespace {
decision::DecisionInput input(std::string id = "task") {
    core::Task task;
    task.task_id.value = std::move(id);
    task.goal_revision = core::GoalRevision{2};
    task.plan_revision = core::PlanRevision{3};
    decision::DecisionInput result{core::TaskSnapshot(task)};
    tool::ToolDescriptor tool;
    tool.tool_id = "inspect";
    tool.tool_version = "1";
    result.tools = tool::ToolSnapshot::create(core::ToolSnapshotVersion{4}, {tool}).value();
    return result;
}
void response(decision::DecisionInput& in, std::string operation, model::FinishReason reason) {
    auto& r = in.model_response.emplace();
    r.task_id = in.task.task().task_id;
    r.goal_revision = in.task.task().goal_revision;
    r.operation_id.value = std::move(operation);
    r.finish_reason = reason;
    auto& obs = in.last_observation.emplace();
    obs.status = core::OperationStatus::Succeeded;
    obs.operation_id = r.operation_id;
}
model::ModelToolCall call(std::string id) { return {std::move(id), "inspect", core::Value::Object{}, "{}"}; }
}

CK_TEST(ReactPolicy, BindsCallsToInferenceAndNeverReplaysThem) {
    ReactPolicyConfig config;
    config.context_requirements = "recent";
    config.output_constraint.mode = model::OutputConstraintMode::JsonObject;
    ReactDecisionPolicy policy(config);
    auto in = input();
    auto decision = policy.decide(in).value();
    CK_EXPECT_EQ(decision.based_on_goal_revision, in.task.task().goal_revision);
    CK_EXPECT_EQ(decision.based_on_plan_revision, in.task.task().plan_revision);
    const auto* infer = std::get_if<core::InferProposal>(&decision.proposal);
    CK_ASSERT_TRUE(infer);
    CK_EXPECT_EQ(infer->purpose, "reason");
    CK_EXPECT_EQ(infer->context_requirements, core::Value("recent"));
    CK_EXPECT_TRUE(infer->constraints.get_if<core::Value::Object>());
    response(in, "A", model::FinishReason::ToolCalls);
    in.model_response->tool_calls = {call("call-1")};
    auto first = policy.decide(in).value();
    auto* one = std::get_if<core::ToolCallProposal>(&first.proposal);
    CK_ASSERT_TRUE(one);
    CK_EXPECT_EQ(one->model_call_id, "call-1");
    CK_EXPECT_EQ(one->source_inference_operation_id, core::OperationId{"A"});
    CK_EXPECT_EQ(one->tool_snapshot_version, in.tools.version());
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
    in.last_observation->operation_id.value = "tool-receipt";
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
    response(in, "B", model::FinishReason::ToolCalls);
    in.model_response->tool_calls = {call("1"), call("2")};
    auto batch = policy.decide(in).value();
    auto* many = std::get_if<core::BatchProposal>(&batch.proposal);
    CK_ASSERT_TRUE(many && many->calls.size() == 2);
    for (unsigned i = 0; i < 2; ++i) {
        auto& item = std::get<core::ToolCallProposal>(many->calls[i]);
        CK_EXPECT_EQ(item.model_call_id, std::to_string(i+1));
        CK_EXPECT_EQ(item.source_inference_operation_id, core::OperationId{"B"});
        CK_EXPECT_EQ(item.tool_snapshot_version, in.tools.version());
    }
    response(in, "A", model::FinishReason::ToolCalls);
    in.model_response->tool_calls = {call("call-1")};
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
}

CK_TEST(ReactPolicy, RecoveryAndTerminalReasons) {
    ReactDecisionPolicy policy;
    auto in = input();
    response(in, "unknown-tool", model::FinishReason::ToolCalls);
    in.model_response->tool_calls = {call("ok"), call("bad")};
    in.model_response->tool_calls.back().tool_id = "invented";
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
    response(in, "final", model::FinishReason::Stop);
    in.model_response->text = "ready";
    in.last_observation->operation_id.value = "different";
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
    in.last_observation->operation_id.value = "final";
    auto complete = policy.decide(in).value();
    CK_ASSERT_EQ(complete.kind(), core::DecisionKind::Complete);
    CK_EXPECT_EQ(std::get<core::CompleteProposal>(complete.proposal).output, core::Value("ready"));
    // A rejected completion or NeedsMoreWork leaves the last inference in the input.
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
    for (auto reason : {model::FinishReason::Length, model::FinishReason::Error, model::FinishReason::Cancelled,
                        model::FinishReason::ContentFiltered, model::FinishReason::TimedOut}) {
        response(in, std::to_string(static_cast<int>(reason)), reason);
        in.model_response->tool_calls = {call("do-not-run")};
        CK_EXPECT_EQ(policy.decide(in).value().kind(), reason == model::FinishReason::Length ?
                     core::DecisionKind::Infer : core::DecisionKind::Fail);
    }
    response(in, "empty", model::FinishReason::Stop);
    CK_EXPECT_EQ(policy.decide(in).value().kind(), core::DecisionKind::Infer);
    ReactPolicyConfig config;
    config.allow_empty_final_text = true;
    CK_EXPECT_EQ(ReactDecisionPolicy(config).decide(in).value().kind(), core::DecisionKind::Complete);
}

CK_TEST(ReactPolicy, ConcurrentRedeliveryAndIndependentTasks) {
    ReactDecisionPolicy policy;
    std::atomic<int> completions{0};
    std::vector<std::thread> workers;
    for (int i = 0; i < 16; ++i) workers.emplace_back([&, i] {
        auto in = input(std::to_string(i % 4));
        response(in, "shared-id", model::FinishReason::Stop);
        in.model_response->text = "done";
        for (int j = 0; j < 20; ++j)
            if (policy.decide(in).value().kind() == core::DecisionKind::Complete) ++completions;
    });
    for (auto& worker : workers) worker.join();
    CK_EXPECT_EQ(completions.load(), 4);
}

CK_TEST(Validators, OrderedEvidenceAndMonotonicFailure) {
    using Status = decision::CompletionStatus;
    core::Task task;
    task.facts["existing"] = false;
    const core::TaskSnapshot snapshot(task);
    NonEmptyOutputCompletionValidator output;
    EvidenceRequiredCompletionValidator evidence(2, {"existing","receipt"});
    CompositeCompletionValidator composite({&output, &evidence});
    core::CompleteProposal proposal;
    proposal.evidence_artifacts.push_back({"one"});
    auto result = composite.validate(snapshot, proposal);
    CK_EXPECT_EQ(result.status, Status::NeedsMoreWork);
    CK_EXPECT_EQ(result.missing_evidence, (std::vector<std::string>{"output","evidence_artifacts[1]","receipt"}));
    proposal.output = "";
    CK_EXPECT_EQ(output.validate(snapshot, proposal).status, Status::NeedsMoreWork);
    proposal.output = false;
    CK_EXPECT_EQ(output.validate(snapshot, proposal).status, Status::Satisfied);
    for (auto validators : {std::vector<const decision::ICompletionValidator*>{nullptr, &evidence, &output},
                            std::vector<const decision::ICompletionValidator*>{&output, &evidence, nullptr}}) {
        auto failed = CompositeCompletionValidator(validators).validate(snapshot, proposal);
        CK_EXPECT_EQ(failed.status, Status::Failed);
        CK_EXPECT_TRUE(failed.error.has_value());
        CK_EXPECT_EQ(failed.missing_evidence, (std::vector<std::string>{"evidence_artifacts[1]","receipt"}));
    }
    task.facts["receipt"] = 1;
    proposal.evidence_artifacts.push_back({"two"});
    CK_EXPECT_EQ(composite.validate(core::TaskSnapshot(task), proposal).status, Status::Satisfied);
}
