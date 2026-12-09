#include "ck_test.hpp"

#include <concrete/modules/tools/schema_validator.hpp>
#include <concrete/modules/tools/static_tool_registry.hpp>
#include <concrete/modules/tools/tool_pipeline.hpp>

#include <atomic>
#include <chrono>
#include <limits>
#include <thread>

namespace {
using namespace concrete;
using namespace modules::tools;
using core::Value;
using Object = Value::Object;
using Array = Value::Array;
using Code = core::ErrorCode;
using Status = core::OperationStatus;
using Invocation = tool::ToolInvocationStatus;
using Risk = tool::ToolRiskLevel;
using Effect = core::SideEffectClass;

tool::ToolDescriptor descriptor(std::string id = "test") {
    tool::ToolDescriptor desc;
    desc.tool_id = std::move(id);
    desc.tool_version = "v1";
    desc.input_schema = Object{{"type", "object"}};
    desc.confirmation_policy = tool::ToolConfirmationPolicy::None;
    desc.risk_level = Risk::Low;
    return desc;
}

CK_TEST(Registry, ValidationVisibilityAndRegistrationOrder) {
    auto a = descriptor("z"), b = descriptor("b"), c = descriptor("a");
    CK_EXPECT_FALSE(StaticToolRegistry::create({a, a}).ok());
    CK_EXPECT_FALSE(StaticToolRegistry::create({descriptor("")}).ok());
    a.tool_version.clear();
    CK_EXPECT_FALSE(StaticToolRegistry::create({a}).ok());
    a.tool_version = "v2";
    b.required_permissions = {"p", "q"};
    c.risk_level = Risk::High;
    auto registry = StaticToolRegistry::create({a, b, c}, core::ToolSnapshotVersion{37}).value();
    const auto* ptr = registry.find("b");
    CK_ASSERT_TRUE(ptr);
    CK_EXPECT_FALSE(registry.find("missing"));
    const auto empty = registry.snapshot({}).value();
    CK_EXPECT_TRUE(empty.tools().empty());
    tool::ToolSelectionFilter filter{{"a", "b", "z"}, {"p"}, Risk::Low};
    auto selected = registry.snapshot(filter).value();
    CK_ASSERT_EQ(selected.tools().size(), 1u);
    CK_EXPECT_EQ(selected.tools()[0].tool_id, "z");
    filter.max_risk_level = Risk::Critical;
    filter.granted_permissions.push_back("q");
    selected = registry.snapshot(filter).value();
    CK_ASSERT_EQ(selected.tools().size(), 3u);
    CK_EXPECT_EQ(selected.tools()[0].tool_id, "z");
    CK_EXPECT_EQ(selected.tools()[1].tool_id, "b");
    CK_EXPECT_EQ(selected.tools()[2].tool_id, "a");
    CK_EXPECT_EQ(selected.version(), core::ToolSnapshotVersion{37});
    CK_EXPECT_EQ(registry.find("b"), ptr);
}

CK_TEST(Schema, TypesNestedConstraintsAndExactNumbers) {
    const std::pair<const char*, Value> types[] = {{"null", nullptr}, {"boolean", true}, {"integer", 4},
        {"number", 0.5}, {"string", "x"}, {"array", Array{}}, {"object", Object{}}};
    for (const auto& [type, value] : types) {
        CK_EXPECT_TRUE(SchemaValidator::validate(Object{{"type", type}}, value).ok());
        CK_EXPECT_FALSE(SchemaValidator::validate(Object{{"type", type}}, value.type() == Value::Type::Null ?
            Value{false} : Value{}).ok());
    }
    Value schema = Object{{"type", "object"}, {"required", Array{"names"}}, {"additionalProperties", false},
        {"properties", Object{{"names", Object{{"type", "array"}, {"minItems", 1}, {"maxItems", 2},
            {"items", Object{{"type", "string"}, {"minLength", 1}, {"maxLength", 2}, {"enum", Array{"🔑", "ab", "abc", ""}}}}}}}}};
    CK_EXPECT_TRUE(SchemaValidator::validate(schema, Object{{"names", Array{"🔑", "ab"}}}).ok());
    for (const Array& bad : std::vector<Array>{{}, {"ab", "ab", "ab"}, {"abc"}, {""}, {"xy"}, {1}}) {
        CK_EXPECT_FALSE(SchemaValidator::validate(schema, Object{{"names", bad}}).ok());
    }
    CK_EXPECT_FALSE(SchemaValidator::validate(schema, Object{}).ok());
    CK_EXPECT_FALSE(SchemaValidator::validate(schema, Object{{"names", Array{"ab"}}, {"other", 1}}).ok());
    CK_EXPECT_FALSE(SchemaValidator::validate(schema, Object{{"names", Array{"ab"}}, {std::string("names\0x", 7), Array{"ab"}}}).ok());
    Value range = Object{{"minimum", -4.5}, {"maximum", 9007199254740992.0}};
    CK_EXPECT_TRUE(SchemaValidator::validate(range, -4.5).ok());
    CK_EXPECT_FALSE(SchemaValidator::validate(range, -5).ok());
    CK_EXPECT_FALSE(SchemaValidator::validate(range, 9007199254740993LL).ok());
    CK_EXPECT_TRUE(SchemaValidator::validate(Object{{"enum", Array{Object{{"a", 1}}}}}, Object{{"a", 1.0}}).ok());
    CK_EXPECT_TRUE(SchemaValidator::validate(Object{{"minLength", 1.0}, {"maxLength", 0x1p70}}, "a").ok());
    CK_EXPECT_FALSE(SchemaValidator::validate(Object{{"maxLength", 0.5}}, "").ok());
}

CK_TEST(Schema, MalformedUnusedBranchesFailClosed) {
    const std::vector<Value> malformed = {nullptr, false, Object{{"type", "int"}}, Object{{"type", Array{"string"}}},
        Object{{"required", "one"}}, Object{{"required", Array{"a", "a"}}}, Object{{"properties", Array{}}},
        Object{{"properties", Object{{"absent", Object{{"type", false}}}}}}, Object{{"additionalProperties", 1}},
        Object{{"enum", Array{}}}, Object{{"enum", Array{1, 1.0}}}, Object{{"maximum", "9"}},
        Object{{"minimum", std::numeric_limits<double>::infinity()}}, Object{{"minItems", -1}},
        Object{{"maxLength", false}}, Object{{"items", false}}, Object{{"unsupported", true}}};
    for (const auto& bad : malformed) {
        auto result = SchemaValidator::validate(bad, Object{});
        CK_ASSERT_TRUE(!result.ok());
        CK_EXPECT_EQ(result.error().code, Code::InvalidArgument);
    }
    CK_EXPECT_FALSE(SchemaValidator::validate(Object{}, std::numeric_limits<double>::quiet_NaN()).ok());
    CK_EXPECT_FALSE(SchemaValidator::validate(Object{}, std::string("\xc0\x80", 2)).ok());
}

using ReceiptResult = core::Result<tool::OperationReceipt>;
using Release = resource::LeaseReleaseKind;

tool::OperationReceipt receipt_for(const tool::ToolCall& call, Status status, bool stopped) {
    tool::OperationReceipt r;
    r.operation_id = call.operation_id;
    r.call_id = call.call_id;
    r.tool_id = call.tool_id;
    r.tool_version = call.tool_version;
    r.status = status;
    r.raw_output = Object{{"details", Array{Object{{"token", "private"}, {"label", "🔑"}}}}};
    r.error = core::Error{Code::BackendError, "original error", "backend", true};
    r.evidence_artifacts = {{"proof"}, {"audit"}};
    r.observed_at = core::SystemTimePoint{std::chrono::seconds(5)};
    r.backend_stopped_confirmed = stopped;
    r.side_effect = Effect::IdempotentWrite;
    return r;
}

void expect_receipt(const tool::OperationReceipt& actual, const tool::OperationReceipt& expected) {
    CK_EXPECT_EQ(actual.operation_id, expected.operation_id);
    CK_EXPECT_EQ(actual.call_id, expected.call_id);
    CK_EXPECT_EQ(actual.tool_id, expected.tool_id);
    CK_EXPECT_EQ(actual.tool_version, expected.tool_version);
    CK_EXPECT_EQ(actual.status, expected.status);
    CK_EXPECT_EQ(actual.raw_output, expected.raw_output);
    CK_EXPECT_EQ(actual.error.has_value(), expected.error.has_value());
    if (actual.error && expected.error) {
        CK_EXPECT_EQ(actual.error->code, expected.error->code);
        CK_EXPECT_EQ(actual.error->message, expected.error->message);
        CK_EXPECT_EQ(actual.error->source, expected.error->source);
        CK_EXPECT_EQ(actual.error->retryable, expected.error->retryable);
    }
    CK_EXPECT_EQ(actual.evidence_artifacts, expected.evidence_artifacts);
    CK_EXPECT_EQ(actual.observed_at, expected.observed_at);
    CK_EXPECT_EQ(actual.backend_stopped_confirmed, expected.backend_stopped_confirmed);
    CK_EXPECT_EQ(actual.side_effect, expected.side_effect);
}

struct Executor final : tool::IToolExecutor {
    std::vector<tool::ToolCall> calls;
    tool::IToolReceiptSink* sink = nullptr;
    std::atomic<unsigned> cancellations{0};
    std::function<ReceiptResult(const tool::ToolCall&)> action = [](const auto& c) {
        return ReceiptResult::success(receipt_for(c, Status::Succeeded, true));
    };
    ReceiptResult execute(const tool::ToolCall& c, tool::IToolReceiptSink* target) override {
        calls.push_back(c);
        sink = target;
        return action(c);
    }
    void request_cancel(const core::OperationId&) noexcept override { ++cancellations; }
};

struct Manager final : resource::IResourceManager, resource::IResourceReleaser {
    resource::DeviceProfile profile;
    core::OperationId owner;
    resource::LeaseId lease_id{"lease"};
    resource::PoolUsageSnapshot usage{};
    std::optional<Release> released;
    unsigned admissions = 0, reconciliations = 0;
    resource::AdmissionStatus status = resource::AdmissionStatus::Granted;
    bool error = false, give_lease = true;
    std::function<void(const resource::ResourceRequest&)> on_grant;
    std::function<void()> on_unconfirmed;
    const resource::DeviceProfile& device_profile() const noexcept override { return profile; }
    core::Result<resource::AdmissionDecision> admit(const resource::ResourceRequest& req,
        std::shared_ptr<resource::IAdmissionObserver> observer) override {
        using Result = core::Result<resource::AdmissionDecision>;
        ++admissions;
        CK_EXPECT_FALSE(observer);
        if (error) return Result::failure({Code::BackendError, "unavailable"});
        resource::AdmissionDecision decision;
        decision.status = status;
        if (give_lease && status == resource::AdmissionStatus::Granted) {
            owner = req.operation_id;
            usage.active_leases = 1;
            usage.allocated_bytes = req.workspace_peak_bytes;
            decision.lease.emplace(lease_id, owner, resource::PhysicalPoolId{"pool"}, usage.allocated_bytes, 1, *this);
            if (on_grant) on_grant(req);
        }
        return Result::success(std::move(decision));
    }
    void cancel_queued(const resource::WorkloadId&) noexcept override {}
    void release_lease(const resource::LeaseId& id, const core::OperationId& op, Release kind) noexcept override {
        CK_EXPECT_EQ(id, lease_id);
        CK_EXPECT_EQ(op, owner);
        CK_EXPECT_EQ(usage.active_leases, 1u);
        usage.active_leases = 0;
        released = kind;
        if (kind == Release::Unconfirmed) {
            if (on_unconfirmed) on_unconfirmed();
            usage.unconfirmed_bytes = usage.allocated_bytes;
        } else {
            usage.allocated_bytes = 0;
        }
    }
    void confirm_backend_stopped(const resource::LeaseId& id, const core::OperationId& op) noexcept override {
        ++reconciliations;
        CK_EXPECT_EQ(id, lease_id);
        CK_EXPECT_EQ(op, owner);
        CK_EXPECT_TRUE(usage.unconfirmed_bytes > 0);
        usage.unconfirmed_bytes = usage.allocated_bytes = 0;
    }
    void rollback_unused_lease(const resource::LeaseId& id, const core::OperationId& op) noexcept override {
        release_lease(id, op, Release::UnusedRollback);
    }
    resource::ResourceSnapshot snapshot() const override { return {{}, {usage}, {}, {}}; }
};

struct Fixture {
    tool::ToolDescriptor desc;
    StaticToolRegistry registry;
    tool::ToolSnapshot proposed, live;
    governance::PermissionAuthorizationPolicy policy{{"test"}, Risk::Critical};
    Executor executor;
    Manager manager;
    ToolPipelineDependencies deps;
    core::Task task;
    core::CancelSource cancel;
    tool::ToolCall call;
    std::vector<std::string> grants;
    Object facts;
    std::optional<tool::ConfirmationRecord> confirmation;
    core::SteadyTimePoint now = std::chrono::steady_clock::now();

    explicit Fixture(tool::ToolDescriptor d = descriptor())
        : desc(std::move(d)), registry(StaticToolRegistry::create({desc}).value()),
          proposed(tool::ToolSnapshot::create(core::ToolSnapshotVersion{1}, {desc}).value()), live(proposed),
          deps{registry, {{"test", &executor}}, governance::MonotonicGuardChain(policy)} {
        call.tool_id = desc.tool_id;
        call.tool_version = desc.tool_version;
        call.tool_snapshot_version = proposed.version();
        call.operation_id = {"op"};
        call.call_id = "call";
        call.task_id = task.task_id = {"task"};
        call.step_id = {"step"};
        call.goal_revision = task.goal_revision = core::GoalRevision{4};
        call.arguments = Object{};
        call.cancel_token = cancel.token();
        grants = desc.required_permissions;
        deps.resource_manager = &manager;
        deps.resource_request_builder = [](const auto&, const auto&, const auto&) {
            resource::ResourceRequest req;
            req.workspace_peak_bytes = 64;
            return req;
        };
    }
    core::Result<tool::ToolExecutionResult> invoke(ToolPipeline& pipeline, tool::IToolReceiptSink* sink = nullptr) {
        core::TaskSnapshot snapshot(task);
        return pipeline.invoke(call, proposed, {snapshot, live, grants, facts, confirmation, now}, sink);
    }
};

CK_TEST(Pipeline, RejectsInvalidFrozenAndLiveBindingsBeforeAdmission) {
    Fixture f;
    ToolPipeline pipeline(f.deps);
    const auto initial = f.call;
    auto blocked = [&](Code expected) {
        auto r = f.invoke(pipeline);
        if (r.ok()) {
            CK_EXPECT_EQ(r.value().status, Invocation::Rejected);
            CK_EXPECT_EQ(r.value().guard_outcome.error_code, expected);
        } else {
            CK_EXPECT_EQ(r.error().code, expected);
        }
        CK_EXPECT_TRUE(f.executor.calls.empty());
        CK_EXPECT_EQ(f.manager.admissions, 0u);
        f.call = initial;
        f.live = f.proposed;
    };
    f.call.call_id.clear(); blocked(Code::InvalidArgument);
    f.call.tool_id.clear(); blocked(Code::InvalidArgument);
    f.call.operation_id.value.clear(); blocked(Code::InvalidArgument);
    f.call.tool_id = "unlisted"; blocked(Code::VersionMismatch);
    f.call.tool_version = "v2"; blocked(Code::VersionMismatch);
    f.call.tool_snapshot_version = core::ToolSnapshotVersion{2}; blocked(Code::VersionMismatch);
    f.call.task_id = {"other"}; blocked(Code::StaleDecision);
    f.call.goal_revision = core::GoalRevision{3}; blocked(Code::StaleDecision);
    f.task.state = core::TaskState::Completed; blocked(Code::IllegalStateTransition);
    f.task.state = core::TaskState::Running;
    f.live = tool::ToolSnapshot::create(core::ToolSnapshotVersion{2}, {f.desc}).value(); blocked(Code::VersionMismatch);
    auto changed = f.desc;
    changed.tool_version = "v2";
    f.live = tool::ToolSnapshot::create(f.proposed.version(), {changed}).value(); blocked(Code::VersionMismatch);
    changed = f.desc;
    changed.confirmation_policy = tool::ToolConfirmationPolicy::Required;
    f.live = tool::ToolSnapshot::create(f.proposed.version(), {changed}).value(); blocked(Code::VersionMismatch);
    f.live = tool::ToolSnapshot::create(f.proposed.version(), {}).value(); blocked(Code::VersionMismatch);
    f.call.arguments = false; blocked(Code::InvalidArgument);
    f.call.deadline = core::Deadline::at(f.now); blocked(Code::Timeout);
    f.cancel.cancel(); blocked(Code::Cancelled);
}

struct AllowGuard final : tool::ISecurityGuard {
    std::string_view name() const noexcept override { return "allow"; }
    tool::GuardVerdict evaluate(const tool::GuardContext&) const override { return {tool::GuardVerdictKind::Allow, "allow", {}, {}, {}}; }
};

CK_TEST(Pipeline, RechecksBoundArgumentsPermissionsAndInterlocksAfterConfirmation) {
    auto desc = descriptor();
    desc.confirmation_policy = tool::ToolConfirmationPolicy::Required;
    desc.required_permissions = {"use"};
    Fixture f(desc);
    governance::PermissionAuthorizationPolicy empty;
    AllowGuard allow;
    ToolPipelineDependencies deps{f.registry, f.deps.executors, governance::MonotonicGuardChain(empty, {&allow})};
    deps.resource_manager = &f.manager;
    deps.resource_request_builder = f.deps.resource_request_builder;
    ToolPipeline denied(deps);
    CK_EXPECT_EQ(f.invoke(denied).value().guard_outcome.error_code, Code::PermissionDenied);

    using Rule = governance::EnvironmentFactRule;
    governance::EnvironmentFactGuard interlock({{"ready", true, Rule::Match::Required, tool::GuardVerdictKind::Deny, {}}});
    ToolPipelineDependencies checked{f.registry, f.deps.executors, governance::MonotonicGuardChain(f.policy, {&allow, &interlock})};
    checked.resource_manager = &f.manager;
    checked.resource_request_builder = f.deps.resource_request_builder;
    std::string site = "A";
    checked.host_argument_binder = [&](const auto&, const auto&, const auto&) {
        return core::Result<Object>::success({{"site", site}});
    };
    ToolPipeline pipeline(checked);
    f.call.host_bound_arguments = {{"trace", 42}, {"site", "old"}};
    f.call.arguments = Object{{"site", "spoof"}};
    f.call.tool_version.clear();  // Normalize to the frozen version before binding.
    f.facts["ready"] = true;
    auto prompt = f.invoke(pipeline).value();
    CK_ASSERT_EQ(prompt.status, Invocation::ConfirmationRequired);
    CK_ASSERT_TRUE(prompt.confirmation_prompt);
    f.confirmation = tool::ConfirmationRecord{"test", "v1", prompt.confirmation_prompt->arguments_fingerprint,
        f.task.goal_revision, "user", true, f.now + std::chrono::hours(1)};
    site = "B";
    CK_EXPECT_EQ(f.invoke(pipeline).value().status, Invocation::ConfirmationRequired);
    site = "A";
    f.confirmation->expires_at = f.now;
    CK_EXPECT_EQ(f.invoke(pipeline).value().status, Invocation::ConfirmationRequired);
    f.confirmation->expires_at += std::chrono::hours(1);
    f.facts["ready"] = false;
    CK_EXPECT_EQ(f.invoke(pipeline).value().guard_outcome.error_code, Code::GuardRejected);
    f.facts["ready"] = true;
    f.grants.clear();
    CK_EXPECT_EQ(f.invoke(pipeline).value().guard_outcome.error_code, Code::PermissionDenied);
    CK_EXPECT_TRUE(f.executor.calls.empty());
    CK_EXPECT_EQ(f.manager.admissions, 0u);
    f.grants = {"use"};
    CK_EXPECT_EQ(f.invoke(pipeline).value().status, Invocation::Executed);
    CK_ASSERT_EQ(f.executor.calls.size(), 1u);
    CK_EXPECT_EQ(f.executor.calls[0].host_bound_arguments.at("site"), Value{"A"});
    CK_EXPECT_EQ(f.executor.calls[0].host_bound_arguments.at("trace"), Value{42});
    CK_EXPECT_EQ(f.executor.calls[0].tool_version, "v1");
    CK_EXPECT_EQ(f.executor.calls[0].arguments, f.call.arguments);
}

CK_TEST(Pipeline, AdmissionErrorsAndPreDispatchRollback) {
    for (int scenario = 0; scenario < 6; ++scenario) {
        Fixture f;
        switch (scenario) {
        case 0: f.manager.status = resource::AdmissionStatus::Rejected; break;
        case 1: f.manager.status = resource::AdmissionStatus::Queued; break;
        case 2: f.manager.give_lease = false; break;
        case 3: f.manager.error = true; break;
        case 4: f.manager.on_grant = [&](const auto&) { f.cancel.cancel(); }; break;
        case 5: f.deps.executors["test"] = nullptr; break;
        }
        ToolPipeline pipeline(f.deps);
        auto result = f.invoke(pipeline);
        if (scenario == 5) {
            CK_ASSERT_TRUE(!result.ok());
            CK_EXPECT_EQ(result.error().code, Code::NotFound);
            CK_EXPECT_EQ(f.manager.admissions, 0u);
        } else {
            CK_ASSERT_TRUE(result.ok());
            CK_EXPECT_EQ(result.value().status, Invocation::Rejected);
            CK_EXPECT_EQ(result.value().guard_outcome.error_code, scenario == 4 ? Code::Cancelled : Code::ResourceUnavailable);
        }
        CK_EXPECT_TRUE(f.executor.calls.empty());
        if (scenario == 4) CK_EXPECT_EQ(f.manager.released, Release::UnusedRollback);
        CK_EXPECT_EQ(f.manager.usage.allocated_bytes, 0u);
    }
}

CK_TEST(Pipeline, TightensDeadlineAndRechecksAfterGrant) {
    auto desc = descriptor();
    desc.default_timeout = std::chrono::hours(1);
    Fixture f(desc);
    ToolPipeline pipeline(f.deps);
    for (const auto hours : {2, 1}) {
        f.call.deadline = core::Deadline::after(std::chrono::minutes(45 * hours), f.now);
        auto result = f.invoke(pipeline);
        CK_ASSERT_TRUE(result.ok());
        CK_ASSERT_TRUE(!f.executor.calls.empty());
        CK_EXPECT_EQ(f.executor.calls.back().deadline.remaining(f.now), std::chrono::minutes(hours == 2 ? 60 : 45));
    }
    desc.default_timeout = std::chrono::milliseconds(2);
    Fixture slow(desc);
    slow.manager.on_grant = [&](const auto& req) {
        CK_EXPECT_EQ(req.deadline.remaining(slow.now), desc.default_timeout);
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    };
    ToolPipeline slow_pipeline(slow.deps);
    CK_EXPECT_EQ(slow.invoke(slow_pipeline).value().guard_outcome.error_code, Code::Timeout);
    CK_EXPECT_TRUE(slow.executor.calls.empty());
    CK_EXPECT_EQ(slow.manager.released, Release::UnusedRollback);
}

CK_TEST(Pipeline, PreSubmissionErrorsCanRetryAndRollBack) {
    for (std::size_t limit : {0u, 3u}) {
        Fixture f;
        f.deps.retry_policy.max_attempts = limit;
        f.executor.action = [](const auto&) {
            return ReceiptResult::failure({Code::BackendError, "no dispatch", {}, true});
        };
        ToolPipeline pipeline(f.deps);
        auto result = f.invoke(pipeline);
        CK_ASSERT_TRUE(!result.ok());
        CK_EXPECT_EQ(result.error().message, "no dispatch");
        CK_EXPECT_EQ(f.executor.calls.size(), limit == 0 ? 1u : limit);
        CK_EXPECT_EQ(f.manager.released, Release::UnusedRollback);
        CK_EXPECT_EQ(f.manager.usage.allocated_bytes, 0u);
    }
}

CK_TEST(Pipeline, ControlledRetryUsesReceiptCertaintyEffectAndBudget) {
    for (auto effect : {Effect::ReadOnly, Effect::IdempotentWrite, Effect::NonIdempotent}) {
        auto desc = descriptor();
        desc.side_effect = effect;
        Fixture f(desc);
        f.deps.retry_policy.max_attempts = 3;
        f.executor.action = [&](const auto& c) {
            return ReceiptResult::success(receipt_for(c, f.executor.calls.size() == 3 ? Status::Succeeded : Status::Failed, true));
        };
        ToolPipeline pipeline(f.deps);
        auto result = f.invoke(pipeline).value();
        CK_ASSERT_TRUE(result.receipt);
        CK_EXPECT_EQ(result.receipt->status, effect == Effect::NonIdempotent ? Status::Failed : Status::Succeeded);
        CK_EXPECT_EQ(f.executor.calls.size(), effect == Effect::NonIdempotent ? 1u : 3u);
        CK_EXPECT_EQ(f.manager.admissions, 1u);
        CK_EXPECT_EQ(f.manager.released, Release::BackendStoppedConfirmed);
    }
    for (bool cancelled : {true, false}) {
        auto desc = descriptor();
        desc.side_effect = Effect::ReadOnly;
        Fixture f(desc);
        f.deps.retry_policy.max_attempts = 2;
        f.executor.action = [&](const auto& c) {
            auto receipt = receipt_for(c, Status::Failed, true);
            receipt.error->retryable = cancelled;
            if (cancelled) {
                f.cancel.cancel();
                CK_EXPECT_TRUE(c.cancel_token.is_cancelled());
            }
            return ReceiptResult::success(receipt);
        };
        ToolPipeline pipeline(f.deps);
        auto result = f.invoke(pipeline).value();
        CK_EXPECT_EQ(result.receipt->status, Status::Failed);
        CK_EXPECT_EQ(f.executor.calls.size(), 1u);
    }
}

struct BrokenRenderer final : IToolResultRenderer {
    tool::ModelToolView render(const tool::ToolCall&, const tool::OperationReceipt&) const override {
        return {"other", "wrong", "presentation unavailable", {}, false, false,
                core::Error{Code::InternalError, "view error"}};
    }
};

CK_TEST(Pipeline, UnconfirmedUnknownKeepsChargeAndFactsUntilLateStop) {
    auto desc = descriptor();
    desc.side_effect = Effect::ReadOnly;
    Fixture f(desc);
    BrokenRenderer renderer;
    f.deps.renderer = &renderer;
    f.deps.retry_policy.max_attempts = 5;
    auto original = receipt_for(f.call, Status::Unknown, false);
    f.executor.action = [&](const auto&) { return ReceiptResult::success(original); };
    ToolPipeline pipeline(f.deps);
    auto result = f.invoke(pipeline).value();
    CK_ASSERT_EQ(result.status, Invocation::Executed);
    CK_ASSERT_TRUE(result.receipt && result.model_view && result.model_view->render_error);
    expect_receipt(*result.receipt, original);
    CK_EXPECT_EQ(result.model_view->render_error->message, "view error");
    CK_EXPECT_EQ(result.model_view->call_id, f.call.call_id);
    CK_EXPECT_EQ(result.model_view->tool_id, f.call.tool_id);
    CK_EXPECT_EQ(f.executor.calls.size(), 1u);
    CK_EXPECT_EQ(f.manager.released, Release::Unconfirmed);
    CK_EXPECT_EQ(f.manager.usage.active_leases, 0u);
    CK_EXPECT_EQ(f.manager.usage.unconfirmed_bytes, 64u);
    auto stop = original;
    stop.backend_stopped_confirmed = true;
    stop.operation_id = {"unrelated"};
    pipeline.reconcile_receipt(stop);
    pipeline.request_cancel(f.call.operation_id);
    CK_EXPECT_EQ(f.executor.cancellations.load(), 1u);
    CK_EXPECT_EQ(f.manager.usage.unconfirmed_bytes, 64u);
    stop.operation_id = original.operation_id;
    pipeline.reconcile_receipt(stop);
    pipeline.reconcile_receipt(stop);
    CK_EXPECT_EQ(f.manager.reconciliations, 1u);
    CK_EXPECT_EQ(f.manager.usage.allocated_bytes, 0u);
    expect_receipt(*result.receipt, original);
}

CK_TEST(Renderer, RedactsNestedObjectsAndBoundsTextWithoutChangingReceipt) {
    Fixture f;
    for (auto status : {Status::Cancelled, Status::Unknown}) {
        const auto original = receipt_for(f.call, status, false);
        const auto receipt = original;
        DefaultToolResultRenderer renderer(1024, {"token"});
        auto view = renderer.render(f.call, receipt);
        CK_EXPECT_TRUE(view.redacted);
        CK_EXPECT_FALSE(view.truncated);
        CK_EXPECT_NE(view.rendered_content.find(status == Status::Unknown ? "Unknown" : "Cancelled"), std::string::npos);
        CK_EXPECT_EQ(view.rendered_content.find("Failed"), std::string::npos);
        CK_EXPECT_EQ(view.rendered_content.find("private"), std::string::npos);
        CK_EXPECT_NE(view.rendered_content.find("[redacted]"), std::string::npos);
        const auto* summary = view.structured_summary.get_if<Object>();
        CK_ASSERT_TRUE(summary);
        const Value masked = Object{{"details", Array{Object{{"token", "[redacted]"}, {"label", "🔑"}}}}};
        CK_EXPECT_EQ(summary->at("raw_output"), masked);
        const auto emoji = view.rendered_content.find("🔑");
        CK_ASSERT_TRUE(emoji != std::string::npos);
        auto clipped = DefaultToolResultRenderer(emoji + 2, {"token"}).render(f.call, receipt);
        CK_EXPECT_TRUE(clipped.truncated && clipped.redacted);
        CK_EXPECT_EQ(clipped.rendered_content, view.rendered_content.substr(0, emoji));
        CK_EXPECT_EQ(clipped.structured_summary, view.structured_summary);
        auto zero = DefaultToolResultRenderer(0).render(f.call, receipt);
        CK_EXPECT_TRUE(zero.truncated && zero.rendered_content.empty());
        expect_receipt(receipt, original);
    }
}

struct Collector final : tool::IToolReceiptSink {
    std::vector<tool::OperationReceipt> received;
    void on_receipt(tool::OperationReceipt receipt) noexcept override { received.push_back(std::move(receipt)); }
};

CK_TEST(Pipeline, AcceptedAndConcurrentLateEvidenceAreForwardedVerbatim) {
    Fixture f;
    Collector collector;
    ToolPipeline pipeline(f.deps);
    f.executor.action = [&](const auto& call) { return ReceiptResult::success(receipt_for(call, Status::Accepted, false)); };
    auto result = f.invoke(pipeline, &collector).value();
    CK_ASSERT_EQ(result.status, Invocation::Accepted);
    CK_ASSERT_TRUE(result.receipt && !result.model_view);
    expect_receipt(*result.receipt, receipt_for(f.call, Status::Accepted, false));
    CK_EXPECT_EQ(f.manager.usage.active_leases, 1u);
    CK_ASSERT_TRUE(f.executor.sink && f.executor.sink != &collector);
    CK_EXPECT_EQ(f.invoke(pipeline, &collector).value().status, Invocation::Rejected);
    CK_EXPECT_EQ(f.manager.admissions, 1u);
    pipeline.request_cancel(f.call.operation_id);
    CK_EXPECT_EQ(f.executor.cancellations.load(), 1u);
    auto unknown = receipt_for(f.call, Status::Unknown, false);
    auto stopped = receipt_for(f.call, Status::Cancelled, true);
    f.executor.sink->on_receipt(unknown);
    CK_EXPECT_EQ(f.manager.usage.unconfirmed_bytes, 64u);
    std::vector<std::thread> deliveries;
    for (int i = 0; i < 12; ++i) {
        deliveries.emplace_back([&, i] {
            pipeline.request_cancel(f.call.operation_id);
            f.executor.sink->on_receipt(i % 2 ? stopped : unknown);
        });
    }
    for (auto& thread : deliveries) thread.join();
    CK_EXPECT_EQ(f.manager.reconciliations, 1u);
    CK_EXPECT_EQ(f.manager.usage.allocated_bytes, 0u);
    CK_EXPECT_EQ(collector.received.size(), 13u);
    unsigned cancelled = 0;
    for (const auto& receipt : collector.received) {
        if (receipt.status == Status::Cancelled) ++cancelled;
        expect_receipt(receipt, receipt.status == Status::Cancelled ? stopped : unknown);
    }
    CK_EXPECT_EQ(cancelled, 6u);
}

CK_TEST(Pipeline, ReceiptCanBeatAcceptedAndReenterResourceSettlement) {
    for (bool unknown_first : {true, false}) {
        Fixture f;
        Collector collector;
        ToolPipeline pipeline(f.deps);
        auto stopped = receipt_for(f.call, Status::Succeeded, true);
        if (unknown_first) {
            // Deliver stop evidence while release_lease(Unconfirmed) is still recording its charge.
            f.manager.on_unconfirmed = [&] {
                std::thread late([&] { f.executor.sink->on_receipt(stopped); });
                late.join();
            };
        }
        f.executor.action = [&](const auto& call) {
            f.executor.sink->on_receipt(unknown_first ? receipt_for(call, Status::Unknown, false) : stopped);
            return ReceiptResult::success(receipt_for(call, Status::Accepted, false));
        };
        auto result = f.invoke(pipeline, &collector).value();
        CK_EXPECT_EQ(result.status, Invocation::Accepted);
        CK_EXPECT_FALSE(result.model_view);
        CK_EXPECT_EQ(f.manager.usage.allocated_bytes, 0u);
        CK_EXPECT_EQ(f.manager.released, unknown_first ? Release::Unconfirmed : Release::BackendStoppedConfirmed);
        CK_EXPECT_EQ(f.manager.reconciliations, unknown_first ? 1u : 0u);
        CK_EXPECT_EQ(collector.received.size(), unknown_first ? 2u : 1u);
        pipeline.request_cancel(f.call.operation_id);
        CK_EXPECT_EQ(f.executor.cancellations.load(), 0u);
    }
}

CK_TEST(Pipeline, RegistryAndBinderFailuresPrecedeAdmission) {
    Fixture f;
    for (bool missing : {true, false}) {
        auto changed = f.desc;
        changed.tool_version = "v2";
        const auto registry = StaticToolRegistry::create(missing ? std::vector<tool::ToolDescriptor>{} :
            std::vector<tool::ToolDescriptor>{changed}).value();
        ToolPipelineDependencies deps{registry, f.deps.executors, f.deps.guard_chain};
        deps.resource_manager = &f.manager;
        deps.resource_request_builder = f.deps.resource_request_builder;
        ToolPipeline pipeline(deps);
        CK_EXPECT_EQ(f.invoke(pipeline).value().guard_outcome.error_code, Code::VersionMismatch);
    }
    f.deps.host_argument_binder = [](const auto&, const auto&, const auto&) {
        return core::Result<Object>::failure({Code::InvalidArgument, "no trusted target"});
    };
    ToolPipeline pipeline(f.deps);
    auto result = f.invoke(pipeline);
    CK_ASSERT_TRUE(!result.ok());
    CK_EXPECT_EQ(result.error().message, "no trusted target");
    CK_EXPECT_TRUE(f.executor.calls.empty());
    CK_EXPECT_EQ(f.manager.admissions, 0u);
}

CK_TEST(Pipeline, RetryRetainsLastDispatchedReceiptAndRechecksDeadline) {
    auto desc = descriptor();
    desc.side_effect = Effect::IdempotentWrite;
    Fixture f(desc);
    f.deps.retry_policy.max_attempts = 3;
    auto failed = receipt_for(f.call, Status::Failed, true);
    f.executor.action = [&](const auto&) {
        if (f.executor.calls.size() == 1) return ReceiptResult::success(failed);
        return ReceiptResult::failure({Code::BackendError, "retry never submitted", {}, true});
    };
    ToolPipeline pipeline(f.deps);
    auto result = f.invoke(pipeline).value();
    CK_ASSERT_TRUE(result.receipt);
    expect_receipt(*result.receipt, failed);
    CK_EXPECT_EQ(f.executor.calls.size(), 3u);
    CK_EXPECT_EQ(f.manager.released, Release::BackendStoppedConfirmed);

    Fixture slow(desc);
    slow.deps.retry_policy.max_attempts = 3;
    // Exercise a caller-supplied clock origin and time spent inside execute().
    slow.now = core::SteadyTimePoint{};
    slow.call.deadline = core::Deadline::after(std::chrono::milliseconds(50), slow.now);
    slow.executor.action = [&](const auto& c) {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        return ReceiptResult::success(receipt_for(c, Status::Failed, true));
    };
    ToolPipeline slow_pipeline(slow.deps);
    auto expired = slow.invoke(slow_pipeline).value();
    CK_ASSERT_TRUE(expired.receipt);
    CK_EXPECT_EQ(expired.receipt->status, Status::Failed);
    CK_EXPECT_EQ(slow.executor.calls.size(), 1u);
}

CK_TEST(Pipeline, StageThreeCancellationAndUnconfirmedStopWithoutManager) {
    Fixture f;
    ToolPipeline pipeline(f.deps);
    f.manager.on_grant = [&](const auto&) { pipeline.request_cancel(f.call.operation_id); };
    CK_EXPECT_EQ(f.invoke(pipeline).value().guard_outcome.error_code, Code::Cancelled);
    CK_EXPECT_EQ(f.manager.released, Release::UnusedRollback);
    CK_EXPECT_TRUE(f.executor.calls.empty());

    f.deps.resource_manager = nullptr;
    f.executor.action = [](const auto& c) { return ReceiptResult::success(receipt_for(c, Status::Cancelled, false)); };
    ToolPipeline without_manager(f.deps);
    auto result = f.invoke(without_manager).value();
    CK_ASSERT_TRUE(result.receipt);
    expect_receipt(*result.receipt, receipt_for(f.call, Status::Cancelled, false));
    without_manager.request_cancel(f.call.operation_id);
    CK_EXPECT_EQ(f.executor.cancellations.load(), 1u);
    without_manager.reconcile_receipt(receipt_for(f.call, Status::Cancelled, true));
    without_manager.request_cancel(f.call.operation_id);
    CK_EXPECT_EQ(f.executor.cancellations.load(), 1u);
}

struct ReentrantCollector final : tool::IToolReceiptSink {
    std::function<void()> deliver_late;
    std::vector<Status> statuses;
    void on_receipt(tool::OperationReceipt receipt) noexcept override {
        statuses.push_back(receipt.status);
        if (receipt.status == Status::Unknown) {
            std::thread late(deliver_late);
            late.join();
        }
    }
};

CK_TEST(Pipeline, DownstreamSinkMayReenterFromAnotherThread) {
    Fixture f;
    ReentrantCollector sink;
    ToolPipeline pipeline(f.deps);
    f.executor.action = [](const auto& c) { return ReceiptResult::success(receipt_for(c, Status::Accepted, false)); };
    CK_EXPECT_EQ(f.invoke(pipeline, &sink).value().status, Invocation::Accepted);
    sink.deliver_late = [&] { f.executor.sink->on_receipt(receipt_for(f.call, Status::Cancelled, true)); };
    f.executor.sink->on_receipt(receipt_for(f.call, Status::Unknown, false));
    CK_EXPECT_EQ(sink.statuses, (std::vector<Status>{Status::Unknown, Status::Cancelled}));
    CK_EXPECT_EQ(f.manager.reconciliations, 1u);
}
}  // namespace
