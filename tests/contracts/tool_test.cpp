#include <concrete/contracts/tool/executor.hpp>
#include <concrete/contracts/tool/pipeline.hpp>
#include <concrete/contracts/tool/registry.hpp>

#include "ck_test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <utility>

using namespace concrete::tool;
namespace core = concrete::core;

namespace {
using Kind = GuardVerdictKind;

ToolDescriptor descriptor(std::string name, std::string version) {
    ToolDescriptor tool;
    tool.tool_id = std::move(name);
    tool.tool_version = std::move(version);
    tool.description = "Read a sample";
    tool.input_schema = core::Value::Object{{"type", "object"}};
    return tool;
}
}  // namespace

CK_TEST(ToolSnapshot, ProjectionMatchesExecutionBinding) {
    const auto first = descriptor("z", "v1");
    CK_EXPECT_EQ(first.side_effect, core::SideEffectClass::NonIdempotent);
    CK_EXPECT_EQ(first.risk_level, ToolRiskLevel::High);
    CK_EXPECT_EQ(first.confirmation_policy, ToolConfirmationPolicy::Required);
    CK_EXPECT_FALSE(first.supports_idempotency_key);
    std::vector<ToolDescriptor> definitions{first, descriptor("a", "v2")};
    const auto captured = ToolSnapshot::create(core::ToolSnapshotVersion{42}, definitions);
    CK_ASSERT_TRUE(captured.ok());
    const auto& snapshot = captured.value();
    const auto projected = snapshot.to_model_tool_set();
    definitions.front().input_schema = nullptr;
    definitions.front().tool_version = "new";
    CK_ASSERT_EQ(projected.tools.size(), 2u);
    CK_EXPECT_EQ(projected.tool_snapshot_version, snapshot.version());
    CK_EXPECT_EQ(projected.tools[0].tool_id, "z");
    CK_EXPECT_EQ(projected.tools[1].tool_id, "a");
    for (const auto& spec : projected.tools) {
        const auto* bound = snapshot.find(spec.tool_id);
        CK_ASSERT_TRUE(bound);
        CK_EXPECT_EQ(bound->tool_version, spec.tool_version);
        CK_EXPECT_EQ(bound->description, spec.description);
        CK_EXPECT_EQ(bound->input_schema, spec.input_schema);
    }
    CK_EXPECT_EQ(projected.tools.front().input_schema, first.input_schema);
    CK_EXPECT_FALSE(snapshot.find("") || snapshot.find("missing"));
    for (const auto& invalid : {descriptor("a", "v3"), descriptor("", "v1"), descriptor("unversioned", "")}) {
        definitions.push_back(invalid);
        const auto rejected = ToolSnapshot::create(core::ToolSnapshotVersion{43}, definitions);
        CK_ASSERT_TRUE(!rejected.ok());
        CK_EXPECT_EQ(rejected.error().code, core::ErrorCode::InvalidArgument);
        definitions.pop_back();
    }
}

CK_TEST(ToolGuard, ExhaustiveOrderedVerdictsAndAuthorizationGates) {
    constexpr std::array kinds{Kind::Allow, Kind::Abstain, Kind::Deny, Kind::RequireConfirmation};
    // Enumerate all ordered lists of 0..3 guards, including duplicates, for all eight gate combinations.
    for (unsigned length = 0, lists = 1; length <= 3; ++length, lists *= 4) {
        for (unsigned i = 0; i < lists; ++i) {
            std::vector<GuardVerdict> verdicts;
            auto digits = i;
            bool denied = false;
            bool requested = false;
            for (unsigned n = 0; n < length; ++n) {
                const auto kind = kinds[digits % 4];
                digits /= 4;
                verdicts.push_back({kind, std::to_string(n), {}, {}, {}});
                denied |= kind == Kind::Deny;
                requested |= kind == Kind::RequireConfirmation;
            }
            for (bool authorized : {false, true}) {
                for (bool ready : {false, true}) {
                    for (bool confirmed : {false, true}) {
                        const auto result = aggregate_guard_verdicts(authorized, ready, confirmed, verdicts);
                        Kind expected = Kind::Allow;
                        if (requested || !confirmed) expected = Kind::RequireConfirmation;
                        if (denied || !authorized || !ready) expected = Kind::Deny;
                        CK_EXPECT_EQ(result.kind, expected);
                        CK_EXPECT_EQ(result.error_code == core::ErrorCode::Ok, expected == Kind::Allow);
                        if (denied || (requested && expected == Kind::RequireConfirmation)) {
                            CK_ASSERT_TRUE(result.deciding_guard);
                            CK_EXPECT_EQ(result.deciding_guard->kind, expected);
                        }
                    }
                }
            }
        }
    }
    CK_EXPECT_EQ(GuardVerdict{}.kind, Kind::Deny);
    CK_EXPECT_EQ(MonotonicGuardOutcome{}.kind, Kind::Deny);
}

CK_TEST(ToolGuard, ConfirmationBindsFinalActionUntilExclusiveExpiry) {
    using namespace std::chrono_literals;
    const core::SteadyTimePoint now{10ms};
    ToolCall call;
    call.tool_id = "write";
    call.tool_version = "v2";
    call.goal_revision = core::GoalRevision{3};
    ConfirmationRecord approval{"write", "v2", "host-bound-action", call.goal_revision, "operator", true, now + 1ms};
    auto valid = [&](const ConfirmationRecord& record) { return record.is_valid_for(call, "host-bound-action", now); };
    CK_EXPECT_TRUE(valid(approval));
    CK_EXPECT_FALSE(valid({}));
    CK_EXPECT_FALSE(approval.is_valid_for(call, "different-host-target", now));
    CK_EXPECT_FALSE(approval.is_valid_for(call, "", now));
    CK_EXPECT_FALSE(approval.is_valid_for(call, "host-bound-action", now + 1ms));
    CK_EXPECT_FALSE(approval.is_valid_for(call, "host-bound-action", now + 2ms));
    auto other = approval;
    other.tool_id = "delete";
    CK_EXPECT_FALSE(valid(other));
    other = approval;
    other.tool_version = "v3";
    CK_EXPECT_FALSE(valid(other));
    other = approval;
    other.goal_revision = core::GoalRevision{4};
    CK_EXPECT_FALSE(valid(other));
    other = approval;
    other.approved_by.clear();
    CK_EXPECT_FALSE(valid(other));
    approval.approved = false;
    CK_EXPECT_FALSE(valid(approval));
}

namespace {
// A single statically bound read capability and its test consumer.
struct Catalog final : IToolRegistry {
    ToolDescriptor read = descriptor("read", "2");
    Catalog() {
        read.required_permissions = {"view"};
        read.risk_level = ToolRiskLevel::Low;
        read.side_effect = core::SideEffectClass::ReadOnly;
        read.confirmation_policy = ToolConfirmationPolicy::None;
    }
    const ToolDescriptor* find(std::string_view id) const override { return id == read.tool_id ? &read : nullptr; }
    core::Result<ToolSnapshot> snapshot(const ToolSelectionFilter& filter) const override {
        const auto contains = [](const auto& list, const auto& value) {
            return std::find(list.begin(), list.end(), value) != list.end();
        };
        if (contains(filter.allowed_tool_ids, read.tool_id) && contains(filter.granted_permissions, "view") &&
            read.risk_level <= filter.max_risk_level) {
            return ToolSnapshot::create(core::ToolSnapshotVersion{1}, {read});
        }
        return core::Result<ToolSnapshot>::success({});
    }
};

struct Interlock final : ISecurityGuard {
    std::string_view name() const noexcept override { return "ready"; }
    GuardVerdict evaluate(const GuardContext& input) const override {
        const auto it = input.environment_facts.find("ready");
        const bool ready = it != input.environment_facts.end() && it->second == core::Value{true};
        return {ready ? Kind::Abstain : Kind::Deny, std::string(name()), "sample readiness", {}, {}};
    }
};

struct ReadExecutor final : IToolExecutor {
    unsigned calls = 0;
    void request_cancel(const core::OperationId&) noexcept override {}
    core::Result<OperationReceipt> execute(const ToolCall& call) override {
        ++calls;
        OperationReceipt receipt{call.operation_id, call.call_id, call.tool_id, call.tool_version,
            core::OperationStatus::Succeeded, "private sample", {}, {core::ArtifactId{"sample"}},
            core::SystemTimePoint{}, true, core::SideEffectClass::ReadOnly};
        return core::Result<OperationReceipt>::success(std::move(receipt));
    }
};

class SamplePipeline final : public IToolPipeline {
public:
    SamplePipeline(IToolExecutor& executor, const ISecurityGuard& guard) : executor_(executor), guard_(guard) {}
    std::vector<std::string> permissions;
    core::Result<ToolExecutionResult> invoke(const ToolCall& call, const ToolSnapshot& tools,
            const core::TaskSnapshot& task, const std::optional<ConfirmationRecord>& confirmation) override {
        using Result = core::Result<ToolExecutionResult>;
        const auto* binding = tools.find(call.tool_id);
        if (!binding || binding->tool_version != call.tool_version || tools.version() != call.tool_snapshot_version ||
            task.task().task_id != call.task_id || task.task().goal_revision != call.goal_revision) {
            return Result::failure({core::ErrorCode::VersionMismatch, "stale binding"});
        }
        const GuardContext context{call, *binding, task, permissions, task.task().facts, confirmation};
        const bool authorized = std::find(permissions.begin(), permissions.end(), "view") != permissions.end();
        const bool bound = call.arguments == core::Value(core::Value::Object{}) && call.host_bound_arguments.empty();
        const auto outcome = aggregate_guard_verdicts(authorized, bound,
            binding->confirmation_policy == ToolConfirmationPolicy::None, {guard_.evaluate(context)});
        if (outcome.kind != Kind::Allow) return Result::failure({outcome.error_code, "not dispatched"});
        auto receipt = executor_.execute(call);
        if (!receipt.ok()) return Result::failure(receipt.error());
        ModelToolView view{call.call_id, call.tool_id, {}, {}, false, true,
                           core::Error{core::ErrorCode::BackendError, "renderer unavailable"}};
        return Result::success({std::move(receipt).value(), outcome, std::move(view)});
    }
private:
    IToolExecutor& executor_;
    const ISecurityGuard& guard_;
};
}  // namespace

CK_TEST(ToolPipeline, VisibilityIsSeparateFromAuthorizationAndRendering) {
    Catalog catalog;
    const IToolRegistry& registry = catalog;
    auto hidden = registry.snapshot({});
    CK_ASSERT_TRUE(hidden.ok());
    CK_EXPECT_TRUE(hidden.value().tools().empty());
    CK_ASSERT_TRUE(registry.find("read"));
    auto visible = registry.snapshot({{"read"}, {"view"}, ToolRiskLevel::Low});
    CK_ASSERT_TRUE(visible.ok());
    const auto& tools = visible.value();
    core::Task task;
    task.task_id = core::TaskId{"task"};
    task.facts["ready"] = true;
    const core::TaskSnapshot snapshot{task};
    ToolCall call;
    call.call_id = "call";
    call.tool_id = "read";
    call.tool_version = "2";
    call.tool_snapshot_version = tools.version();
    call.operation_id = core::OperationId{"operation"};
    call.task_id = task.task_id;
    call.arguments = core::Value::Object{};
    Interlock interlock;
    ReadExecutor executor;
    SamplePipeline sample(executor, interlock);
    IToolPipeline& pipeline = sample;
    auto outcome = pipeline.invoke(call, tools, snapshot, {});
    CK_ASSERT_TRUE(!outcome.ok());
    CK_EXPECT_EQ(outcome.error().code, core::ErrorCode::PermissionDenied);
    sample.permissions = {"view"};
    task.facts["ready"] = false;
    outcome = pipeline.invoke(call, tools, core::TaskSnapshot{task}, {});
    CK_ASSERT_TRUE(!outcome.ok());
    CK_EXPECT_EQ(outcome.error().code, core::ErrorCode::GuardRejected);
    CK_EXPECT_EQ(executor.calls, 0u);
    outcome = pipeline.invoke(call, tools, snapshot, {});
    CK_ASSERT_TRUE(outcome.ok());
    auto& result = outcome.value();
    CK_ASSERT_TRUE(result.model_view && result.model_view->render_error);
    CK_EXPECT_EQ(result.guard_outcome.kind, Kind::Allow);
    result.model_view->structured_summary = "unavailable";
    CK_EXPECT_EQ(result.receipt.operation_id, call.operation_id);
    CK_EXPECT_EQ(result.receipt.status, core::OperationStatus::Succeeded);
    CK_EXPECT_EQ(result.receipt.raw_output, core::Value{"private sample"});
    CK_EXPECT_TRUE(result.receipt.backend_stopped_confirmed);
    CK_EXPECT_FALSE(result.receipt.error);
    call.tool_version = "3";
    outcome = pipeline.invoke(call, tools, snapshot, {});
    CK_ASSERT_TRUE(!outcome.ok());
    CK_EXPECT_EQ(outcome.error().code, core::ErrorCode::VersionMismatch);
    CK_EXPECT_EQ(executor.calls, 1u);
    CK_EXPECT_EQ(OperationReceipt{}.status, core::OperationStatus::Unknown);
    CK_EXPECT_FALSE(OperationReceipt{}.backend_stopped_confirmed);
}
