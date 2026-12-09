#include <concrete/runtime/loop/hook_chain.hpp>
#include "ck_test.hpp"


using namespace concrete;
namespace {
struct Hook final : decision::ILifecycleHook {
    Hook(int index, std::vector<int>& order) : index(index), order(order) {}
    int index;
    std::vector<int>& order;
    void mark(int point) { order.push_back(point * 10 + index); }
    decision::TaskCreatedPatch on_task_created(const core::TaskSnapshot&) override {
        mark(0); return {{{"value", index}}, {{"constraint", index}}};
    }
    decision::BeforeDecisionPatch before_decision(const core::TaskSnapshot&) override {
        mark(1); return {{{"value", index}}, {}, index == 2 ? "" : "hint"};
    }
    decision::BeforeInferencePatch before_inference(const core::TaskSnapshot&, const model::ModelRequest&) override {
        mark(2); return {{model::Message{}}, model::OutputConstraint{}};
    }
    decision::AfterInferenceOutcome after_inference(const core::TaskSnapshot&, const model::ModelResponse&) override {
        mark(3); return {std::to_string(index), core::Error{core::ErrorCode::InvalidArgument, std::to_string(index)}};
    }
    decision::BeforeActionVerdict before_action(const core::TaskSnapshot&, const tool::ToolCall& call,
                                                const std::optional<tool::ConfirmationRecord>&) override {
        mark(4);
        CK_EXPECT_EQ(call.host_bound_arguments.at("device"), core::Value{"host"});
        if (index == 2) CK_EXPECT_EQ(call.arguments, core::Value{"changed"});
        decision::BeforeActionVerdict v;
        v.verdict.kind = index == 1 ? tool::GuardVerdictKind::Deny : tool::GuardVerdictKind::Allow;
        if (index == 1) v.revised_arguments = "changed";
        return v;
    }
    decision::AfterActionPatch after_action(const core::TaskSnapshot&, const tool::OperationReceipt& r,
                                            const std::optional<tool::ModelToolView>&) override {
        mark(5); CK_EXPECT_EQ(r.status, core::OperationStatus::Failed);
        return {{core::ArtifactId{std::to_string(index)}}, std::to_string(index)};
    }
    std::optional<decision::CompletionCheckResult> before_task_complete(const core::TaskSnapshot&,
            const core::CompleteProposal&) override {
        mark(6);
        return decision::CompletionCheckResult{index == 1 ? decision::CompletionStatus::Failed :
            decision::CompletionStatus::Satisfied, "check", {std::to_string(index)}, {}};
    }
    void on_task_finished(const core::TaskSnapshot&, const std::optional<core::Error>&) override { mark(7); }
};
}

CK_TEST(HookChain, AllEightBoundariesAreOrderedAndRestrictionsAreMonotonic) {
    std::vector<int> trace;
    Hook first(1, trace), second(2, trace);
    runtime::HookChain chain({nullptr, &first, nullptr, &second});
    core::TaskSnapshot snap{core::Task{}};
    const auto created = chain.run_on_task_created(snap);
    CK_EXPECT_EQ(created.additional_facts.at("value"), core::Value{2});
    CK_EXPECT_EQ(created.additional_constraints.at("constraint"), core::Value{2});
    auto before = chain.run_before_decision(snap);
    CK_EXPECT_EQ(before.domain_hint, "hint");
    const auto inference = chain.run_before_inference(snap, {});
    CK_EXPECT_TRUE(inference.modified());
    CK_EXPECT_EQ(inference.additional_messages.size(), 2u);
    auto after = chain.run_after_inference(snap, {});
    CK_EXPECT_EQ(after.normalized_text, "2");
    CK_EXPECT_EQ(after.rejection->message, "1");
    tool::ToolCall call;
    call.host_bound_arguments = {{"device", "host"}};
    auto checked = chain.run_before_action(snap, call, {});
    CK_EXPECT_TRUE(checked.arguments_modified);
    CK_EXPECT_EQ(checked.verdicts.size(), 2u);
    CK_EXPECT_EQ(checked.outcome.kind, tool::GuardVerdictKind::Deny);
    CK_EXPECT_EQ(checked.call.host_bound_arguments, call.host_bound_arguments);
    tool::OperationReceipt receipt;
    receipt.status = core::OperationStatus::Failed;
    receipt.raw_output = "original";
    auto observed = chain.run_after_action(snap, receipt, {});
    CK_EXPECT_EQ(observed.additional_evidence.size(), 2u);
    CK_EXPECT_EQ(observed.model_summary_hint, "2");
    CK_EXPECT_EQ(receipt.raw_output, core::Value{"original"});
    CK_EXPECT_TRUE(receipt.evidence_artifacts.empty());
    auto verdict = chain.run_before_task_complete(snap, {});
    CK_ASSERT_TRUE(verdict);
    CK_EXPECT_EQ(verdict->missing_evidence, (std::vector<std::string>{"1","2"}));
    CK_EXPECT_EQ(verdict->status, decision::CompletionStatus::Failed);
    chain.run_on_task_finished(snap, {});
    CK_ASSERT_EQ(trace.size(), 16u);
    for (int i = 0; i < 8; ++i) {
        CK_EXPECT_EQ(trace[2*i], i*10+1);
        CK_EXPECT_EQ(trace[2*i+1], i*10+2);
    }
    CK_EXPECT_FALSE(runtime::HookChain{}.run_before_task_complete(snap, {}));
}
