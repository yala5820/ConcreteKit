#include "minimal_agent.hpp"
#include "dispatcher.hpp"

#include <concrete/api/agent_runtime.hpp>
#include <concrete/modules/decision/completion_validators.hpp>
#include <concrete/modules/decision/react_decision_policy.hpp>
#include <concrete/modules/resource/device_profile_loader.hpp>
#include <concrete/modules/resource/fixed_device_resource_manager.hpp>
#include <concrete/modules/routing/model_router.hpp>
#include <concrete/modules/tools/static_tool_registry.hpp>
#include <concrete/runtime/loop/loop_core.hpp>

#include <algorithm>
#include <atomic>

namespace minimal {
using namespace concrete::core;
using namespace std::chrono_literals;

namespace {
using Registry = modules::tools::StaticToolRegistry;
using Resources = modules::resource::FixedDeviceResourceManager;
using Risk = tool::ToolRiskLevel;

Result<std::unique_ptr<Resources>> load_resources() {
    auto profile = modules::resource::DeviceProfileLoader::from_json(R"({
        "profile_id":"generic-edge","profile_version":1,"max_inference_concurrency":1,
        "memory_pools":[{"pool_id":"ram","domain":"shared_soc_memory","budget_bytes":16777216,
                         "safety_headroom_bytes":1048576,"kv_sub_budget_bytes":4194304}]
    })");
    if (!profile.ok()) return Result<std::unique_ptr<Resources>>::failure(profile.error());
    modules::resource::FixedDeviceResourceManagerOptions options;
    options.bytes_per_kv_token = 64;
    return Resources::create(std::move(profile).value(), options);
}

model::InferenceCapabilities replay_capabilities() {
    model::InferenceCapabilities caps;
    caps.model_id = "counter-replay";
    caps.backend_name = "offline";
    caps.location = model::DeploymentLocation::OnDevice;
    caps.context_window_tokens = 4096;
    caps.max_output_tokens = 128;
    caps.peak_workspace_bytes = 65536;
    caps.structured_output.native_tool_calling = model::CapabilitySupport::Supported;
    return caps;
}

Result<Registry> counter_registry() {
    const Value schema = Value::Object{{"type", "object"}, {"additionalProperties", false}};
    return Registry::create({
        {"read_counter", "1", "Read the counter", schema, SideEffectClass::ReadOnly,
         Risk::Low, tool::ToolConfirmationPolicy::None, {"counter.read"}, false, {}},
        {"increment_counter", "1", "Increment the counter once", schema, SideEffectClass::NonIdempotent,
         Risk::Medium, tool::ToolConfirmationPolicy::Required, {"counter.write"}, false, {}}
    });
}

resource::ResourceRequest inference_demand(const model::ModelRequest& input, const model::InferenceCapabilities& caps) {
    resource::ResourceRequest demand;
    demand.pool_name = "ram";
    demand.workspace_peak_bytes = caps.peak_workspace_bytes.value_or(0);
    demand.kv_tokens_requested = caps.context_window_tokens.value_or(0);
    demand.max_output_tokens = input.sampling.max_output_tokens.value_or(0);
    return demand;
}

resource::ResourceRequest tool_demand(const tool::ToolCall& call, const tool::ToolDescriptor&,
                                      const tool::SubmissionContext& live) {
    resource::ResourceRequest demand;
    demand.workload_id.value = call.operation_id.value;
    demand.pool_name = "ram";
    demand.workload_class = resource::WorkloadClass::DomainCompute;
    demand.priority = live.current_task.task().priority;
    demand.workspace_peak_bytes = 1024;
    return demand;
}

class CounterTools final : public tool::IToolExecutor {
public:
    explicit CounterTools(runtime::IExecutor& worker) : worker_(worker) {}
    using Reply = Result<tool::OperationReceipt>;
    Reply execute(const tool::ToolCall& call, tool::IToolReceiptSink* sink) override {
        tool::OperationReceipt receipt;
        receipt.operation_id = call.operation_id;
        receipt.call_id = call.call_id;
        receipt.tool_id = call.tool_id;
        receipt.tool_version = call.tool_version;
        receipt.observed_at = std::chrono::system_clock::now();
        if (call.tool_id == "read_counter") {
            ++reads;
            receipt.side_effect = SideEffectClass::ReadOnly;
            receipt.status = OperationStatus::Succeeded;
            receipt.raw_output = value.load();
            receipt.backend_stopped_confirmed = true;
            return Reply::success(std::move(receipt));
        }
        if (call.tool_id != "increment_counter" || !sink)
            return Reply::failure({ErrorCode::InvalidArgument, "Expected an asynchronous increment"});
        receipt.status = OperationStatus::Accepted;
        CancelSource cancel(call.cancel_token);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.emplace(call.operation_id, cancel);
        }
        if (worker_.post([this, receipt, sink, cancel]() mutable {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (cancel.token().is_cancelled()) {
                    receipt.status = OperationStatus::Cancelled;
                    receipt.error = Error{ErrorCode::Cancelled, "Increment cancelled"};
                } else {
                    receipt.status = OperationStatus::Succeeded;
                    receipt.raw_output = ++value;
                }
                pending_.erase(receipt.operation_id);
            }
            receipt.backend_stopped_confirmed = true;
            receipt.observed_at = std::chrono::system_clock::now();
            sink->on_receipt(std::move(receipt));
        })) return Reply::success(std::move(receipt));
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.erase(call.operation_id);
        return Reply::failure({ErrorCode::ResourceUnavailable, "Counter worker is closed"});
    }
    void request_cancel(const OperationId& id) noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = pending_.find(id);
        if (it != pending_.end()) it->second.cancel();
    }
    std::atomic<int> reads{0};
    std::atomic<int> value{7};
private:
    runtime::IExecutor& worker_;
    std::mutex mutex_;
    std::map<OperationId, CancelSource> pending_;
};

const std::string* field(const Value& value, const char* name) {
    const auto* obj = value.get_if<Value::Object>();
    if (!obj) return nullptr;
    auto it = obj->find(name);
    return it == obj->end() ? nullptr : it->second.get_if<std::string>();
}
}  // namespace

Result<void> LocalOperator::submit(api::IAgentEngine& engine, const OutputDirective& prompt, GoalRevision revision, bool approved) {
    const auto* id = field(prompt.payload, "prompt_id");
    const auto* version = field(prompt.payload, "tool_version");
    const auto* tool = field(prompt.payload, "tool_id");
    const auto* binding = field(prompt.payload, "arguments_fingerprint");
    const auto* goal = field(prompt.payload, "goal_revision");
    if (prompt.kind != OutputDirectiveKind::ConfirmationPrompt || !prompt.operation_id || !id || !version ||
        !tool || !binding || !goal || *goal != std::to_string(revision.value()))
        return Result<void>::failure({ErrorCode::InvalidArgument, "Invalid confirmation prompt"});
    api::ConfirmationReply reply{prompt.task_id, *prompt.operation_id, revision, {*id}, approved};
    tool::ConfirmationRecord record{*tool, *version, *binding, revision, "local-operator", approved,
                                    std::chrono::steady_clock::now() + 30s};
    // AgentRuntime authenticates on the submitting thread. Scope this grant to
    // that call so a concurrent caller cannot consume the operator's decision.
    const auto caller = std::this_thread::get_id();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        decisions_.emplace(caller, Decision{reply, std::move(record)});
    }
    auto result = engine.submit_confirmation(reply);
    std::lock_guard<std::mutex> lock(mutex_);
    decisions_.erase(caller);
    return result;
}

std::optional<tool::ConfirmationRecord> LocalOperator::authenticate(const api::ConfirmationReply& reply,
        const TaskSnapshot& snapshot, SteadyTimePoint now) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = decisions_.find(std::this_thread::get_id());
    if (it == decisions_.end()) return {};
    const auto& signed_reply = it->second.reply;
    if (snapshot.task().task_id != reply.task_id || signed_reply.prompt_id != reply.prompt_id || signed_reply.operation_id != reply.operation_id ||
        signed_reply.task_id != reply.task_id || signed_reply.goal_revision != reply.goal_revision ||
        signed_reply.approved != reply.approved || now >= it->second.record.expires_at) return {};
    auto record = std::move(it->second.record);
    decisions_.erase(it);
    return record;
}

void OutputMailbox::on_directive(const OutputDirective& directive) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        directives_.push_back(directive);
    }
    changed_.notify_all();
}

std::optional<OutputDirective> OutputMailbox::wait(const TaskId& id, OutputDirectiveKind kind) {
    std::unique_lock<std::mutex> lock(mutex_);
    auto match = [&] {
        return std::find_if(directives_.begin(), directives_.end(), [&](const auto& d) {
            return d.task_id == id && d.kind == kind;
        });
    };
    if (!changed_.wait_for(lock, 5s, [&] { return match() != directives_.end(); })) return {};
    return *match();
}

struct MinimalAgent::Composition {
    std::unique_ptr<Resources> resources;
    Registry registry;
    modules::model::ReplayModelProvider replay;
    modules::routing::FixedModelRouter router;
    modules::model::InferenceService inference;
    modules::session::AppendOnlySessionEventLog log;
    modules::context::CharBudgetTokenEstimator estimator;
    modules::context::DefaultContextBuilder context{{"Use the counter tools and report their results.", {}, &estimator}};
    governance::PermissionAuthorizationPolicy permissions{{"read_counter", "increment_counter"}, Risk::Medium};
    governance::RiskPolicyGuard risk{Risk::Medium, Risk::Medium};
    governance::EnvironmentFactGuard environment{{{"ready", true}}};
    modules::tools::DefaultToolResultRenderer renderer;
    runtime::ThreadPoolExecutor strands{1};
    runtime::ThreadPoolExecutor backend{1};
    CounterTools counter{backend};
    modules::tools::ToolPipeline pipeline;
    modules::decision::ReactDecisionPolicy policy;
    modules::decision::NonEmptyOutputCompletionValidator validator;
    runtime::TaskScheduler scheduler{strands};
    Dispatcher dispatcher;
    runtime::LoopCore loop;
    api::AgentRuntime runtime;

    Composition(std::unique_ptr<Resources> manager, Registry catalog, tool::ToolSnapshot visible,
                LocalOperator& principal, Replay handler, std::vector<decision::ILifecycleHook*> hooks)
        : resources(std::move(manager)), registry(std::move(catalog)), replay(replay_capabilities(), std::move(handler)),
          router({"replay", replay.capabilities(), {}, {}, 0}), inference({{"replay", &replay}}, resources.get(), inference_demand),
          pipeline({registry, {{"read_counter", &counter}, {"increment_counter", &counter}},
                    governance::MonotonicGuardChain(permissions, {&risk, &environment}), {}, resources.get(), tool_demand, &renderer}),
          dispatcher(std::move(visible), scheduler, backend, log, context, estimator, router, inference, pipeline, renderer),
          loop({policy, dispatcher, scheduler, &validator, &dispatcher, std::move(hooks),
                [this](const OutputDirective& d) { runtime.emit_output(d); },
                [this](const auto& id, auto when, auto event) { (void)scheduler.schedule_timer(id, when, std::move(event)); }}),
          runtime({scheduler, api::bind_mode_driver(loop), {}, nullptr,
                   [&principal](const auto& reply, const auto& task, auto now) {
                       return principal.authenticate(reply, task, now);
                   }}) {}

    void shutdown() {
        runtime.shutdown();
        if (runtime.readiness() != api::ReadinessState::Stopped) return;  // Owner drains after a callback.
        scheduler.shutdown();
        backend.shutdown();  // Join all receipts while the dispatcher and event sink are alive.
        strands.shutdown();
        resources->shutdown();
    }
};

MinimalAgent::MinimalAgent(std::unique_ptr<Composition> root) : root_(std::move(root)) {}
MinimalAgent::~MinimalAgent() { shutdown(); }

Result<std::unique_ptr<MinimalAgent>> MinimalAgent::create(LocalOperator& principal, Replay handler,
        std::vector<decision::ILifecycleHook*> hooks) {
    using ResultType = Result<std::unique_ptr<MinimalAgent>>;
    auto manager = load_resources();
    if (!manager.ok()) return ResultType::failure(manager.error());
    auto registry = counter_registry();
    if (!registry.ok()) return ResultType::failure(registry.error());
    auto visible = registry.value().snapshot({{"read_counter", "increment_counter"}, {"counter.read", "counter.write"}, Risk::Medium});
    if (!visible.ok()) return ResultType::failure(visible.error());
    auto root = std::make_unique<Composition>(std::move(manager).value(), std::move(registry).value(),
        std::move(visible).value(), principal, std::move(handler), std::move(hooks));
    auto ready = root->runtime.set_readiness(api::ReadinessState::ServiceReady);
    if (!ready.ok()) return ResultType::failure(ready.error());
    return ResultType::success(std::unique_ptr<MinimalAgent>(new MinimalAgent(std::move(root))));
}

api::IAgentEngine& MinimalAgent::engine() { return root_->runtime; }
void MinimalAgent::set_tool_access(std::vector<std::string> perms, bool ready) { root_->dispatcher.set_access(std::move(perms), ready); }
const session::ISessionEventLog& MinimalAgent::log() const { return root_->log; }
std::vector<model::ModelRequest> MinimalAgent::requests() const { return root_->replay.requests(); }
resource::PoolUsageSnapshot MinimalAgent::ram() const { return root_->resources->snapshot().pools.front(); }
int MinimalAgent::reads() const { return root_->counter.reads.load(); }
int MinimalAgent::counter() const { return root_->counter.value.load(); }
void MinimalAgent::shutdown() { root_->shutdown(); }

}  // namespace minimal
