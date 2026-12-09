#include "ck_test.hpp"

#include <concrete/governance/fingerprint.hpp>
#include <concrete/governance/monotonic_guard.hpp>

#include <algorithm>
#include <chrono>

namespace {
using namespace concrete;
using namespace governance;
using Kind = tool::GuardVerdictKind;
using Risk = tool::ToolRiskLevel;
using Policy = tool::ToolConfirmationPolicy;

struct Fixture {
    tool::ToolCall call;
    tool::ToolDescriptor desc;
    core::TaskSnapshot task{core::Task{}};
    std::vector<std::string> granted;
    core::Value::Object facts;
    std::optional<tool::ConfirmationRecord> confirmation;
    core::SteadyTimePoint now{std::chrono::seconds(123)};
    PermissionAuthorizationPolicy allow{{"test"}, Risk::Critical};

    Fixture() {
        desc.tool_id = call.tool_id = "test";
        desc.tool_version = call.tool_version = "v1";
        desc.confirmation_policy = Policy::None;
        call.task_id = {"task"};
        call.step_id = {"step"};
        call.operation_id = {"op"};
        call.call_id = "call";
        call.arguments = core::Value::Object{{"number", 1.5}};
        call.host_bound_arguments = {{"target", "a"}};
    }
    tool::GuardContext context() const { return {call, desc, task, granted, facts, confirmation}; }
    void approve() {
        confirmation = tool::ConfirmationRecord{call.tool_id, call.tool_version, tool_call_fingerprint(call),
            call.goal_revision, "operator", true, now + std::chrono::seconds(1)};
    }
};

struct RecordingGuard final : tool::ISecurityGuard {
    RecordingGuard(Kind k, std::vector<Kind>& log) : kind(k), calls(log) {}
    Kind kind;
    std::vector<Kind>& calls;
    std::string_view name() const noexcept override { return "recording"; }
    tool::GuardVerdict evaluate(const tool::GuardContext&) const override {
        calls.push_back(kind);
        return {kind, {}, {}, {}, {}};
    }
};

CK_TEST(Governance, ExplicitAuthorizationAndMonotonicVeto) {
    Fixture f;
    std::vector<Kind> calls;
    RecordingGuard allow{Kind::Allow, calls}, abstain{Kind::Abstain, calls};
    RecordingGuard deny{Kind::Deny, calls}, prompt{Kind::RequireConfirmation, calls};
    PermissionAuthorizationPolicy unlisted;
    f.desc.risk_level = Risk::Low;
    MonotonicGuardChain empty(unlisted, {&allow, &abstain});
    CK_EXPECT_EQ(empty.evaluate(f.context(), f.now).outcome.error_code, core::ErrorCode::PermissionDenied);
    CK_EXPECT_TRUE(f.allow.is_authorized(f.context()));
    f.desc.required_permissions = {"read", "write"};
    f.granted = {"read"};
    CK_EXPECT_FALSE(f.allow.is_authorized(f.context()));
    f.granted.push_back("write");
    CK_EXPECT_TRUE(f.allow.is_authorized(f.context()));
    f.desc.risk_level = Risk::High;
    CK_EXPECT_FALSE(PermissionAuthorizationPolicy({"test"}, Risk::Low).is_authorized(f.context()));
    CK_EXPECT_EQ(MonotonicGuardChain(f.allow, {nullptr}).evaluate(f.context(), f.now).outcome.kind, Kind::Deny);
    CK_EXPECT_EQ(MonotonicGuardChain(f.allow, {}, [](const auto&) { return false; })
        .evaluate(f.context(), f.now).outcome.kind, Kind::Deny);

    std::vector<RecordingGuard*> guards{&abstain, &allow, &prompt, &deny};
    do {
        calls.clear();
        std::vector<const tool::ISecurityGuard*> order(guards.begin(), guards.end());
        auto result = MonotonicGuardChain(f.allow, order).evaluate(f.context(), f.now);
        CK_EXPECT_EQ(result.outcome.kind, Kind::Deny);
        CK_ASSERT_EQ(calls.size(), guards.size());
        for (std::size_t i = 0; i < calls.size(); ++i) CK_EXPECT_EQ(calls[i], guards[i]->kind);
    } while (std::next_permutation(guards.begin(), guards.end(), [](auto a, auto b) { return a->kind < b->kind; }));
}

CK_TEST(Governance, ConfirmationBindsEveryActionFieldAndExpiry) {
    Fixture f;
    f.desc.confirmation_policy = Policy::Required;
    MonotonicGuardChain chain(f.allow);
    const auto outcome = [&] { return chain.evaluate(f.context(), f.now).outcome.kind; };
    CK_EXPECT_EQ(outcome(), Kind::RequireConfirmation);
    f.approve();
    CK_EXPECT_EQ(outcome(), Kind::Allow);
    const auto saved = f.confirmation;
    const auto call = f.call;
    const auto invalid = [&] {
        CK_EXPECT_NE(outcome(), Kind::Allow);
        f.call = call;
        f.confirmation = saved;
    };
    f.confirmation->tool_id += "!"; invalid();
    f.confirmation->tool_version += "!"; invalid();
    f.confirmation->goal_revision = core::GoalRevision{4}; invalid();
    f.confirmation->arguments_fingerprint.clear(); invalid();
    f.confirmation->approved = false; invalid();
    f.confirmation->approved_by.clear(); invalid();
    f.confirmation->expires_at = f.now; invalid();
    f.call.tool_version += "!"; invalid();
    f.call.goal_revision = core::GoalRevision{2}; invalid();
    f.call.tool_snapshot_version = core::ToolSnapshotVersion{2}; invalid();
    f.call.arguments = core::Value::Array{"number", 1.5}; invalid();
    f.call.host_bound_arguments["target"] = "b"; invalid();
    f.call.task_id.value += "!"; invalid();
    f.call.step_id.value += "!"; invalid();
    f.call.operation_id.value += "!"; invalid();
    f.call.call_id += "!"; invalid();
    f.desc.confirmation_policy = Policy::Optional;
    f.confirmation->approved = false; invalid();
    f.desc.confirmation_policy = Policy::None;
    f.confirmation->expires_at = f.now; invalid();
}

CK_TEST(Governance, CanonicalEncodingHasTypedAndLengthFramedBoundaries) {
    Fixture f;
    f.call.arguments = core::Value::Array{nullptr, true, -1, 1.5, std::string("x\0y", 3)};
    const auto original = tool_call_fingerprint(f.call);
    CK_EXPECT_NE(original.find("FAB1C-1;D000000000000f83fE3:"), std::string::npos);
    CK_EXPECT_EQ(original, tool_call_fingerprint(tool::ToolCall(f.call)));
    f.call.arguments = core::Value::Array{nullptr, true, -1, 1.5, "x", "y"};
    CK_EXPECT_NE(original, tool_call_fingerprint(f.call));
    f.call.task_id = {"a:"};
    f.call.step_id = {"b"};
    const auto delimited = tool_call_fingerprint(f.call);
    f.call.task_id = {"a"};
    f.call.step_id = {":b"};
    CK_EXPECT_NE(delimited, tool_call_fingerprint(f.call));
}

CK_TEST(Governance, RiskAndLiveFactsCanPromptOrVetoAnApproval) {
    Fixture f;
    RiskPolicyGuard risk{Risk::High, Risk::Medium};
    using Rule = EnvironmentFactRule;
    EnvironmentFactGuard facts({{"ready", true, Rule::Match::Required, Kind::RequireConfirmation, "Proceed?"},
                                {"blocked", true, Rule::Match::Forbidden, Kind::Deny, {}}});
    MonotonicGuardChain chain(f.allow, {&risk, &facts});
    auto result = chain.evaluate(f.context(), f.now);
    CK_ASSERT_TRUE(result.confirmation_prompt);
    CK_EXPECT_EQ(result.confirmation_prompt->guard_name, risk.name());
    CK_EXPECT_EQ(result.confirmation_prompt->arguments_fingerprint, tool_call_fingerprint(f.call));
    CK_EXPECT_EQ(result.confirmation_prompt->goal_revision, f.call.goal_revision);
    CK_EXPECT_EQ(result.confirmation_prompt->tool_snapshot_version, f.call.tool_snapshot_version);
    f.desc.risk_level = Risk::Low;
    result = chain.evaluate(f.context(), f.now);
    CK_ASSERT_TRUE(result.confirmation_prompt);
    CK_EXPECT_EQ(result.confirmation_prompt->prompt, "Proceed?");
    f.facts["ready"] = true;
    CK_EXPECT_EQ(chain.evaluate(f.context(), f.now).outcome.kind, Kind::Allow);
    f.desc.risk_level = Risk::High;
    f.approve();
    CK_EXPECT_EQ(chain.evaluate(f.context(), f.now).outcome.kind, Kind::Allow);
    f.facts["blocked"] = true;
    CK_EXPECT_EQ(chain.evaluate(f.context(), f.now).outcome.kind, Kind::Deny);
    f.facts.clear();
    f.desc.risk_level = Risk::Critical;
    CK_EXPECT_EQ(chain.evaluate(f.context(), f.now).outcome.kind, Kind::Deny);
}
}  // namespace
