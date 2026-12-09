#include <concrete/modules/model/inference_service.hpp>
#include <concrete/modules/model/local_engine_boundary.hpp>
#include <concrete/modules/model/openai_http_provider.hpp>
#include <concrete/modules/model/replay_model_provider.hpp>
#include "ck_test.hpp"

#include <atomic>
#include <condition_variable>
#include <limits>
#include <thread>

using namespace concrete;
using namespace concrete::modules::model;

CK_TEST(LocalEngine, BuildOptionAndFactory) {
    CK_EXPECT_EQ(llama_cpp_support_enabled(), CK_TEST_LLAMA_ENABLED != 0);
    auto result = create_llama_cpp_provider({});
    CK_ASSERT_TRUE(!result.ok());
    CK_EXPECT_EQ(result.error().code, core::ErrorCode::ResourceUnavailable);
}
namespace {
using model::FinishReason;
using core::ErrorCode;
using model::CapabilitySupport;
using namespace std::chrono_literals;
using Reply = core::Result<model::ModelResponse>;

model::ModelRequest request() {
    model::ModelRequest r;
    r.request_id.value = "req";
    r.task_id.value = "task";
    r.session_id.value = "session";
    r.goal_revision = core::GoalRevision{3};
    r.step_id.value = "step";
    r.operation_id.value = "operation";
    r.model_profile_id = "edge";
    r.messages.push_back({model::MessageRole::User, {model::TextPart{"hello"}}, {}, {}});
    r.tools = model::ModelToolSet{core::ToolSnapshotVersion{5}, {{"inspect","look",core::Value::Object{},"1"}}};
    return r;
}

model::InferenceCapabilities caps(model::DeploymentLocation location = model::DeploymentLocation::LocalServer) {
    model::InferenceCapabilities c;
    c.model_id = "test-model";
    c.location = location;
    c.structured_output.json_object = c.structured_output.json_schema_subset =
        c.structured_output.sampling_grammar = CapabilitySupport::Supported;
    c.cache.prefix_reuse = CapabilitySupport::Supported;
    return c;
}

class Observer final : public model::IStreamObserver {
public:
    std::vector<model::StreamEvent> events;
    std::function<void()> after_delta;
    void on_event(const model::StreamEvent& event) override {
        events.push_back(event);
        if (after_delta && (std::holds_alternative<model::TextDelta>(event.payload) ||
                            std::holds_alternative<model::ToolCallDelta>(event.payload))) after_delta();
    }
    void check(const model::ModelRequest& r, FinishReason reason, bool stopped) const {
        CK_ASSERT_TRUE(!events.empty());
        for (std::size_t i = 0; i < events.size(); ++i) {
            CK_EXPECT_EQ(events[i].sequence_no, i);
            CK_EXPECT_EQ(events[i].request_id, r.request_id);
            if (i + 1 < events.size()) CK_EXPECT_TRUE(std::holds_alternative<model::TextDelta>(events[i].payload) ||
                                                      std::holds_alternative<model::ToolCallDelta>(events[i].payload));
        }
        const auto& end = events.back().payload;
        if (reason == FinishReason::Error || reason == FinishReason::TimedOut) {
            auto failed = std::get_if<model::StreamFailed>(&end);
            CK_ASSERT_TRUE(failed);
            CK_EXPECT_EQ(failed->backend_stopped_confirmed, stopped);
        } else if (reason == FinishReason::Cancelled) {
            auto cancelled = std::get_if<model::StreamCancelled>(&end);
            CK_ASSERT_TRUE(cancelled);
            CK_EXPECT_EQ(cancelled->backend_stopped_confirmed, stopped);
        } else {
            auto complete = std::get_if<model::StreamCompleted>(&end);
            CK_ASSERT_TRUE(complete);
            CK_EXPECT_EQ(complete->response.finish_reason, reason);
            CK_EXPECT_EQ(complete->response.backend_stopped_confirmed, stopped);
        }
    }
};

class Http final : public IHttpClient {
public:
    std::vector<HttpRequest> sent;
    std::vector<std::string> cancelled;
    std::string sse;
    std::size_t chunk = 1;
    HttpResponse response{200, {}, {}, true};
    core::Result<HttpResponse> send(const HttpRequest& input) override {
        sent.push_back(input);
        return core::Result<HttpResponse>::success(response);
    }
    core::Result<HttpResponse> send_stream(const HttpRequest& input, IHttpStreamSink& sink) override {
        sent.push_back(input);
        for (std::size_t i = 0; i < sse.size(); i += chunk) {
            if (!sink.on_chunk(std::string_view(sse).substr(i, chunk))) break;
        }
        return core::Result<HttpResponse>::success(response);
    }
    void cancel(std::string_view tag) noexcept override { cancelled.emplace_back(tag); }
};

OpenAiHttpProviderConfig config() {
    OpenAiHttpProviderConfig c;
    c.model_name = "test-model";
    c.endpoint_url = "memory://completion";
    c.capabilities = caps();
    return c;
}
std::string frame(std::string_view json) { return "data: " + std::string(json) + "\r\n\r\n"; }
const auto first = frame(R"({"choices":[{"index":0,"delta":{"content":"hi"}}]})");
const auto tool_start = frame(R"({"choices":[{"delta":{"tool_calls":[{"index":1,"id":"b","function":{"name":"sec","arguments":"{"}},{"index":0,"id":"a","function":{"name":"fir","arguments":"{\"x\":"}}]}}]})");
const auto tool_end = frame(R"({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"1","function":{"name":"st","arguments":"1}"}},{"index":1,"id":"2","function":{"name":"ond","arguments":"}"}}]},"finish_reason":"tool_calls"}]})");
const auto tool_finish = frame(R"({"choices":[{"delta":{},"finish_reason":"tool_calls"}]})");
const auto stop = frame(R"({"choices":[{"delta":{},"finish_reason":"stop"}]})");
const auto usage = frame(R"({"choices":[],"usage":{"prompt_tokens":12,"completion_tokens":4,"prompt_tokens_details":{"cached_tokens":7}}})");
const auto done = frame("[DONE]");

void check_ids(const model::ModelResponse& out, const model::ModelRequest& in) {
    CK_EXPECT_EQ(out.request_id, in.request_id);
    CK_EXPECT_EQ(out.operation_id, in.operation_id);
    CK_EXPECT_EQ(out.step_id, in.step_id);
    CK_EXPECT_EQ(out.session_id, in.session_id);
    CK_EXPECT_EQ(out.goal_revision, in.goal_revision);
    CK_EXPECT_EQ(out.task_id, in.task_id);
    CK_EXPECT_EQ(out.tool_snapshot_version, in.tools->tool_snapshot_version);
}

enum class Scenario { Complete, Truncated, Malformed, Cancel };
ReplayTurn turn_for(Scenario scenario, bool stopped) {
    ReplayTurn turn;
    turn.backend_stopped_confirmed = stopped;
    turn.finish_reason = FinishReason::ToolCalls;
    turn.deltas = {model::TextDelta{"hi"}, model::ToolCallDelta{1,"b","sec","{"},
                   model::ToolCallDelta{0,"a","fir","{\"x\":"}};
    if (scenario == Scenario::Complete) {
        turn.deltas.emplace_back(model::ToolCallDelta{0,"1","st","1}"});
        turn.deltas.emplace_back(model::ToolCallDelta{1,"2","ond","}"});
        turn.metrics.prompt_tokens = 12;
        turn.metrics.generated_tokens = 4;
        turn.metrics.reused_prompt_tokens = 7;
    } else if (scenario == Scenario::Truncated) turn.truncated = true;
    return turn;
}

// The assertions and entry point here are identical for both providers.
void contract_stream(model::IModelProvider& provider, Scenario scenario, bool stopped) {
    auto r = request();
    Observer observer;
    if (scenario == Scenario::Cancel) observer.after_delta = [&] { provider.request_cancel(r.request_id); };
    auto reply = provider.infer_stream(r, observer);
    CK_ASSERT_TRUE(reply.ok());
    auto& response = reply.value();
    check_ids(response, r);
    const auto reason = scenario == Scenario::Complete ? FinishReason::ToolCalls :
        (scenario == Scenario::Cancel ? FinishReason::Cancelled : FinishReason::Error);
    CK_EXPECT_EQ(response.finish_reason, reason);
    CK_EXPECT_EQ(response.backend_stopped_confirmed, stopped);
    observer.check(r, reason, stopped);
    if (scenario == Scenario::Complete) {
        CK_EXPECT_EQ(response.text, "hi");
        CK_EXPECT_EQ(response.metrics.prompt_tokens, 12u);
        CK_EXPECT_EQ(response.metrics.generated_tokens, 4u);
        CK_EXPECT_EQ(response.metrics.reused_prompt_tokens, 7u);
        CK_EXPECT_FALSE(response.metrics.kv_active_bytes.has_value());
        CK_ASSERT_EQ(response.tool_calls.size(), 2u);
        CK_EXPECT_EQ(response.tool_calls[0].call_id, "a1");
        CK_EXPECT_EQ(response.tool_calls[0].tool_id, "first");
        CK_EXPECT_EQ(response.tool_calls[0].arguments, core::Value(core::Value::Object{{"x",1}}));
        CK_EXPECT_EQ(response.tool_calls[1].call_id, "b2");
        CK_EXPECT_EQ(response.tool_calls[1].tool_id, "second");
        CK_EXPECT_EQ(response.tool_calls[1].arguments, core::Value(core::Value::Object{}));
        CK_ASSERT_EQ(observer.events.size(), 6u);
        CK_EXPECT_TRUE(std::holds_alternative<model::ToolCallDelta>(observer.events[1].payload));
        const auto& end = std::get<model::StreamCompleted>(observer.events.back().payload);
        CK_EXPECT_EQ(end.response.tool_calls[0].raw_arguments, response.tool_calls[0].raw_arguments);
    } else {
        CK_EXPECT_TRUE(response.error.has_value());
        CK_EXPECT_TRUE(response.tool_calls.empty());
        CK_EXPECT_FALSE(response.metrics.prompt_tokens.has_value());
        if (scenario == Scenario::Cancel) CK_EXPECT_EQ(observer.events.size(), 2u);
    }
}

void contract_preflight(model::IModelProvider& provider) {
    auto r = request();
    auto denied = [&](ErrorCode code) {
        Observer observer;
        auto a = provider.infer(r);
        auto b = provider.infer_stream(r, observer);
        CK_ASSERT_TRUE(!a.ok() && !b.ok());
        CK_EXPECT_EQ(a.error().code, code);
        CK_EXPECT_EQ(b.error().code, code);
        CK_EXPECT_TRUE(observer.events.empty());
    };
    denied(ErrorCode::PermissionDenied);
    r.allow_cloud_upload = true;
    r.output_constraint.mode = model::OutputConstraintMode::SamplingGrammar;
    denied(ErrorCode::InvalidArgument);
    r.output_constraint = {};
    r.deadline = core::Deadline::at(core::SteadyTimePoint::min());
    denied(ErrorCode::Timeout);
    r.deadline = {};
    core::CancelSource source;
    source.cancel();
    r.cancel_token = source.token();
    denied(ErrorCode::Cancelled);
    r.cancel_token = {};
    r.request_id.value.clear();
    denied(ErrorCode::InvalidArgument);
    r.request_id.value = "ok";
    r.messages.clear();
    denied(ErrorCode::InvalidArgument);
}
}  // namespace

CK_TEST(ModelContract, ReplayAndHttpHaveIdenticalStreamingOutcomes) {
    for (auto scenario : {Scenario::Complete, Scenario::Truncated, Scenario::Malformed, Scenario::Cancel}) {
        for (bool stopped : {true, false}) {
            ReplayModelProvider replay(caps(), {turn_for(scenario, stopped)});
            contract_stream(replay, scenario, stopped);
            for (std::size_t chunk : {1, 19, 65536}) {
                Http http;
                http.chunk = chunk;
                http.response.transport_closed_confirmed = stopped;
                http.sse = first + tool_start;
                if (scenario == Scenario::Complete) http.sse += tool_end + usage + done;
                else if (scenario == Scenario::Malformed) http.sse += tool_finish + done;
                auto provider = OpenAiHttpModelProvider::create(config(), http).value();
                contract_stream(*provider, scenario, stopped);
                if (scenario == Scenario::Cancel) CK_EXPECT_EQ(http.cancelled, std::vector<std::string>{"req"});
            }
        }
    }
}

CK_TEST(ModelContract, RejectionsMakeNoTransportCalls) {
    Http http;
    auto c = config();
    c.capabilities.location = model::DeploymentLocation::Cloud;
    c.capabilities.structured_output.sampling_grammar = CapabilitySupport::Unknown;
    auto provider = OpenAiHttpModelProvider::create(c, http).value();
    contract_preflight(*provider);
    ReplayModelProvider replay(c.capabilities, std::vector<ReplayTurn>{});
    contract_preflight(replay);
    CK_EXPECT_EQ(replay.requests().size(), 12u);
    CK_EXPECT_TRUE(http.sent.empty());
}

CK_TEST(OpenAi, BoundRequestSerializationAndCachePrivacy) {
    Http http;
    http.response.body = R"({"model":"deployed","choices":[{"message":{"content":null,"tool_calls":[{"id":"id","type":"function","function":{"name":"inspect","arguments":"{\"x\":\"\\uD83D\\uDE00\"}"}}]},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":12,"completion_tokens":1,"prompt_tokens_details":{"cached_tokens":0}},"timings":{"prompt_ms":1.5,"predicted_ms":2}})";
    auto c = config();
    c.api_key = "credential";
    c.extra_headers = {{"X-Product","test"}};
    c.emit_cache_hint_headers = true;
    auto provider = OpenAiHttpModelProvider::create(c, http).value();
    auto r = request();
    r.messages.insert(r.messages.begin(), {model::MessageRole::System,{model::TextPart{"line\n\"quoted\""}},{},{}});
    r.messages.push_back({model::MessageRole::Assistant, {}, {{"id","inspect",core::Value::Object{}, "{}"}}, {}});
    r.messages.push_back({model::MessageRole::Tool, {model::TextPart{"ok"}}, {}, "id"});
    r.sampling.seed = std::numeric_limits<std::uint64_t>::max();
    r.sampling.temperature = 0.5;
    r.sampling.top_p = 0.25;
    r.sampling.max_output_tokens = 33;
    r.sampling.stop_sequences = {"END"};
    r.output_constraint.mode = model::OutputConstraintMode::JsonSchema;
    r.output_constraint.schema = core::Value::Object{{"type","object"}};
    auto& hint = r.cache_hint.emplace();
    hint.scope.kind = model::CacheScopeKind::ProductPublicReadOnly;
    hint.scope.namespace_id.value = "public.v2";
    hint.session_affinity = core::SessionId{"private-session"};
    hint.compatibility_tag = "private-tag";
    auto reply = provider->infer(r);
    CK_ASSERT_TRUE(reply.ok());
    const auto& out = reply.value();
    CK_ASSERT_EQ(out.finish_reason, FinishReason::ToolCalls);
    CK_EXPECT_EQ(out.model_id, "deployed");
    CK_ASSERT_EQ(out.tool_calls.size(), 1u);
    CK_EXPECT_EQ(out.tool_calls[0].arguments, core::Value(core::Value::Object{{"x",u8"😀"}}));
    CK_EXPECT_EQ(out.metrics.prompt_tokens, 12u);
    CK_EXPECT_EQ(out.metrics.generated_tokens, 1u);
    CK_EXPECT_EQ(out.metrics.reused_prompt_tokens, 0u);
    CK_EXPECT_EQ(out.metrics.cache_metrics_source, model::MetricSource::BackendReported);
    CK_EXPECT_EQ(out.metrics.prefill_time, 1500us);
    CK_EXPECT_EQ(out.metrics.decode_time, 2ms);
    CK_EXPECT_EQ(out.metrics.timing_source, model::MetricSource::BackendReported);
    const auto sent = http.sent.back();
    CK_EXPECT_EQ(sent.url, c.endpoint_url);
    CK_EXPECT_EQ(sent.method, "POST");
    CK_EXPECT_EQ(sent.request_tag, r.request_id.value);
    for (const auto* needle : {R"("role":"system")",R"("role":"user")",R"("role":"assistant")",R"("role":"tool")",
        R"("tool_call_id":"id")",R"("model":"test-model")",R"(line\u000a\"quoted\")",R"("tool_calls":[)",
        R"("tools":[)",R"("description":"look")",R"("parameters":{})",R"("type":"function")",
        R"("type":"json_schema")",R"("schema":{"type":"object"})",R"("seed":18446744073709551615)",
        R"("temperature":0.5)",R"("top_p":0.25)",R"("max_tokens":33)",R"("stop":["END"])",R"("stream":false)"})
        CK_EXPECT_NE(sent.body.find(needle), std::string::npos);
    auto has = [](const HttpRequest& q, std::string name, std::string value) {
        for (const auto& h : q.headers) if (h.name == name && h.value == value) return true;
        return false;
    };
    CK_EXPECT_TRUE(has(sent, "Authorization", "Bearer credential"));
    CK_EXPECT_TRUE(has(sent, "X-Product", "test"));
    CK_EXPECT_TRUE(has(sent, "X-Concrete-Cache-Namespace", "public.v2"));
    for (auto scope : {model::CacheScopeKind::PrivateTask, model::CacheScopeKind::AuthorizedSession}) {
        hint.scope.kind = scope;
        r.output_constraint.mode = model::OutputConstraintMode::JsonObject;
        CK_ASSERT_TRUE(provider->infer(r).ok());
        const auto& q = http.sent.back();
        CK_EXPECT_NE(q.body.find(R"("type":"json_object")"), std::string::npos);
        CK_EXPECT_EQ(q.body.find("private"), std::string::npos);
        for (const auto& h : q.headers) {
            CK_EXPECT_EQ(h.name.find("Cache"), std::string::npos);
            CK_EXPECT_EQ(h.value.find("private"), std::string::npos);
        }
    }
    r.output_constraint.mode = model::OutputConstraintMode::SamplingGrammar;
    r.output_constraint.grammar = "root ::= [0-9]";
    CK_ASSERT_TRUE(provider->infer(r).ok());
    CK_EXPECT_NE(http.sent.back().body.find(R"("grammar":"root ::= [0-9]")"), std::string::npos);
}

CK_TEST(OpenAi, InvalidCallsAndIncompleteFramesNeverBecomeExecutable) {
    for (const auto* bad : {
        R"({"index":0,"id":"id","function":{"name":"inspect","arguments":"[]"}})",
        R"({"index":0,"id":"id","function":{"name":"inspect","arguments":"{}oops"}})",
        R"({"index":0,"id":"id","function":{"name":"","arguments":"{}"}})",
        R"({"index":0,"id":"","function":{"name":"inspect","arguments":"{}"}})",
        R"({"index":0,"id":"id","function":{"name":"inspect","arguments":"{\"x\":1,\"x\":2}"}})",
        R"({"index":0,"id":"id","function":{"name":"inspect","arguments":"{\"x\":\"\\uD800\"}"}})"}) {
        Http http;
        http.sse = frame(std::string(R"({"choices":[{"delta":{"tool_calls":[)") + bad + R"(]},"finish_reason":"tool_calls"}]})") + done;
        auto provider = OpenAiHttpModelProvider::create(config(), http).value();
        Observer observer;
        auto r = request();
        auto out = provider->infer_stream(r, observer).value();
        CK_EXPECT_EQ(out.finish_reason, FinishReason::Error);
        CK_EXPECT_TRUE(out.tool_calls.empty());
        observer.check(r, FinishReason::Error, true);
    }
    for (auto suffix : {std::string{}, std::string("data: [DO"), frame("{invalid") + done}) {
        Http http;
        http.sse = first + tool_start + tool_end + suffix;
        Observer observer;
        auto provider = OpenAiHttpModelProvider::create(config(), http).value();
        auto out = provider->infer_stream(request(), observer).value();
        CK_EXPECT_EQ(out.finish_reason, FinishReason::Error);
        CK_EXPECT_TRUE(out.tool_calls.empty());
    }
}

CK_TEST(OpenAi, HttpErrorsAndOptionalMetrics) {
    Http http;
    auto c = config();
    auto provider = OpenAiHttpModelProvider::create(c, http).value();
    for (int status : {400, 401, 403, 429, 500, 503}) {
        http.response.status_code = status;
        auto out = provider->infer(request()).value();
        CK_ASSERT_TRUE(out.error);
        CK_EXPECT_EQ(out.error->code, status == 401 ? ErrorCode::Unauthorized : status == 403 ? ErrorCode::PermissionDenied :
                     status == 429 || status >= 500 ? ErrorCode::BackendError : ErrorCode::InvalidArgument);
        CK_EXPECT_EQ(out.error->retryable, status == 429 || status >= 500);
    }
    http.response.status_code = 200;
    http.response.body = R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"timings":{"cache_n":3}})";
    auto m = provider->infer(request()).value().metrics;
    CK_EXPECT_EQ(m.reused_prompt_tokens, 3u);
    CK_EXPECT_FALSE(m.prompt_tokens || m.generated_tokens || m.prefill_time);
    c.endpoint_url.clear();
    CK_EXPECT_FALSE(OpenAiHttpModelProvider::create(c, http).ok());
    c = config();
    c.model_name.clear();
    CK_EXPECT_FALSE(OpenAiHttpModelProvider::create(c, http).ok());
}
namespace {
class Local final : public ILocalEngineAdapter {
public:
    int generated = 0;
    int cancelled = 0;
    bool stopped = false;
    LocalEngineOutcome generate(const model::ModelRequest&, const Emit& emit) override {
        ++generated;
        if (emit(model::TextDelta{"local"})) emit(model::ToolCallDelta{0,"x","inspect","{}"});
        return {FinishReason::ToolCalls, {}, {}, stopped};
    }
    void request_cancel(const model::ModelRequestId&) noexcept override { ++cancelled; }
};

class Resources final : public resource::IResourceManager, public resource::IResourceReleaser {
public:
    using Kind = resource::LeaseReleaseKind;
    std::vector<Kind> releases;
    std::optional<std::pair<resource::LeaseId, core::OperationId>> held;
    int confirmations = 0;
    std::function<void()> on_admit;
    std::vector<resource::ResourceRequest> admissions;
    resource::DeviceProfile profile;
    Resources() {
        profile.memory_pools.emplace_back();
        profile.memory_pools.back().pool_id.value = "memory";
    }
    const resource::DeviceProfile& device_profile() const noexcept override { return profile; }
    core::Result<resource::AdmissionDecision> admit(const resource::ResourceRequest& demand,
                                                    std::shared_ptr<resource::IAdmissionObserver>) override {
        admissions.push_back(demand);
        if (on_admit) on_admit();
        resource::AdmissionDecision decision;
        if (held || demand.pool_name == "busy")
            decision.rejection_error = core::Error{ErrorCode::ResourceUnavailable, "Pool occupied"};
        else {
            decision.status = resource::AdmissionStatus::Granted;
            held = std::make_pair(resource::LeaseId{std::to_string(admissions.size())}, demand.operation_id);
            decision.lease.emplace(held->first, held->second, resource::PhysicalPoolId{"memory"}, 20, 1, *this);
        }
        return core::Result<resource::AdmissionDecision>::success(std::move(decision));
    }
    void release_lease(const resource::LeaseId& id, const core::OperationId& op, Kind kind) noexcept override {
        CK_ASSERT_TRUE(held && held->first == id && held->second == op);
        releases.push_back(kind);
        if (kind != Kind::Unconfirmed) held.reset();
    }
    void confirm_backend_stopped(const resource::LeaseId& id, const core::OperationId& op) noexcept override {
        CK_ASSERT_TRUE(held && held->first == id && held->second == op);
        ++confirmations;
        held.reset();
    }
    void cancel_queued(const resource::WorkloadId&) noexcept override {}
    void rollback_unused_lease(const resource::LeaseId&, const core::OperationId&) noexcept override {}
    resource::ResourceSnapshot snapshot() const override { return {}; }
};
ReplayTurn text_turn(bool stopped = true) {
    ReplayTurn turn;
    turn.deltas.emplace_back(model::TextDelta{"ok"});
    turn.backend_stopped_confirmed = stopped;
    return turn;
}
}  // namespace

CK_TEST(LocalEngine, CommonPreflightCancellationAndExplicitStopEvidence) {
    Local engine;
    LocalEngineConfig c;
    c.capabilities = caps(model::DeploymentLocation::Cloud);
    c.capabilities.structured_output.sampling_grammar = CapabilitySupport::Unsupported;
    LocalEngineModelProvider provider(c, engine);
    contract_preflight(provider);
    CK_EXPECT_EQ(engine.generated, 0);
    auto r = request();
    r.allow_cloud_upload = true;
    auto out = provider.infer(r).value();
    CK_ASSERT_EQ(out.tool_calls.size(), 1u);
    CK_EXPECT_FALSE(out.backend_stopped_confirmed);
    Observer observer;
    engine.stopped = true;
    observer.after_delta = [&] { provider.request_cancel(r.request_id); };
    out = provider.infer_stream(r, observer).value();
    observer.check(r, FinishReason::Cancelled, true);
    CK_EXPECT_TRUE(out.tool_calls.empty());
    CK_EXPECT_EQ(engine.cancelled, 1);
    if (llama_cpp_support_enabled()) {
        c.adapter = &engine;
        CK_EXPECT_TRUE(create_llama_cpp_provider(c).ok());
    }
}

CK_TEST(InferenceService, AdmissionRollbackSettlementAndReconciliation) {
    Resources resources;
    auto confirmed = text_turn(), uncertain = text_turn(false);
    uncertain.stream_error = core::Error{ErrorCode::BackendError, "lost transport"};
    ReplayModelProvider provider(caps(), {confirmed, uncertain, confirmed});
    InferenceService service({{"edge",&provider}}, &resources);
    auto r = request();
    CK_ASSERT_TRUE(service.capabilities("edge"));
    CK_EXPECT_EQ(service.capabilities("edge")->location, model::DeploymentLocation::LocalServer);
    CK_EXPECT_FALSE(service.capabilities("missing"));
    auto bad = r;
    bad.messages.clear();
    CK_EXPECT_EQ(service.infer(bad).error().code, ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::UnusedRollback);
    CK_EXPECT_TRUE(provider.requests().empty());
    resources.on_admit = [&] { service.request_cancel(r.request_id); };
    CK_EXPECT_EQ(service.infer(r).error().code, ErrorCode::Cancelled);
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::UnusedRollback);
    CK_EXPECT_TRUE(provider.requests().empty());
    resources.on_admit = {};
    auto clean = service.infer(r).value();
    CK_EXPECT_EQ(clean.finish_reason, FinishReason::Stop);
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::BackendStoppedConfirmed);
    CK_EXPECT_FALSE(resources.held);
    CK_EXPECT_FALSE(clean.metrics.time_to_first_token);
    Observer observer;
    auto error = service.infer_stream(r, observer).value();
    CK_EXPECT_EQ(error.finish_reason, FinishReason::Error);
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::Unconfirmed);
    CK_EXPECT_TRUE(resources.held);
    service.reconcile_backend_stopped({"wrong"});
    CK_EXPECT_TRUE(resources.held);
    CK_EXPECT_EQ(service.infer(r).error().code, ErrorCode::ResourceUnavailable);
    service.reconcile_backend_stopped(r.operation_id);
    service.reconcile_backend_stopped(r.operation_id);
    CK_EXPECT_FALSE(resources.held);
    CK_EXPECT_EQ(resources.confirmations, 1);
    CK_EXPECT_EQ(service.infer(r).value().finish_reason, FinishReason::Stop);
}

CK_TEST(InferenceService, HostTimingPreservesBackendMetricsAndTerminalMatchesReturn) {
    for (bool backend : {true, false}) {
        core::SteadyTimePoint now{};
        auto clock = [&] { return now; };
        auto handler = [&](const model::ModelRequest&) {
            auto turn = text_turn();
            if (backend) {
                turn.metrics.prefill_time = 3ms;
                turn.metrics.timing_source = model::MetricSource::BackendReported;
            }
            now += 7ms;
            return turn;
        };
        ReplayModelProvider provider(caps(), handler, clock);
        Resources resources;
        resources.on_admit = [&] { now += 2ms; };
        InferenceService service({{"edge",&provider}}, &resources, {}, clock);
        Observer observer;
        observer.after_delta = [&] { now += 5ms; };
        auto out = service.infer_stream(request(), observer).value();
        for (auto m : {out.metrics, std::get<model::StreamCompleted>(observer.events.back().payload).response.metrics}) {
            CK_EXPECT_EQ(m.queue_time, 2ms);
            CK_EXPECT_EQ(m.time_to_first_token, 9ms);
            CK_EXPECT_EQ(m.total_time, 14ms);
            CK_EXPECT_EQ(m.prefill_time.has_value(), backend);
            CK_EXPECT_EQ(m.timing_source, backend ? model::MetricSource::Mixed : model::MetricSource::HostMeasured);
            CK_EXPECT_FALSE(m.prompt_tokens || m.reused_prompt_tokens || m.decode_time || m.kv_pool_allocated_bytes);
        }
    }
}

CK_TEST(InferenceService, RoutedFallbackRechecksPermissionDeadlineAndCancellation) {
    auto clock_time = core::SteadyTimePoint{};
    auto clock = [&] { return clock_time; };
    ReplayModelProvider edge(caps(), std::vector<ReplayTurn>{}, clock);
    ReplayModelProvider cloud(caps(model::DeploymentLocation::Cloud), {text_turn()}, clock);
    Resources resources;
    auto builder = [](const model::ModelRequest& r, const model::InferenceCapabilities&) {
        resource::ResourceRequest demand;
        demand.pool_name = r.model_profile_id == "edge" ? "busy" : "memory";
        return demand;
    };
    InferenceService service({{"edge",&edge},{"cloud",&cloud}}, &resources, builder, clock);
    model::RouteDecision route;
    route.model_profile_id = "edge";
    route.fallback_profile_ids = {"cloud"};
    auto r = request();
    CK_EXPECT_EQ(service.infer_routed(r, route).error().code, ErrorCode::PermissionDenied);
    CK_EXPECT_TRUE(cloud.requests().empty());
    r.allow_cloud_upload = true;
    resources.on_admit = [&] { clock_time += 1s; };
    r.deadline = core::Deadline::after(1s, clock_time);
    CK_EXPECT_EQ(service.infer_routed(r, route).error().code, ErrorCode::Timeout);
    CK_EXPECT_TRUE(cloud.requests().empty());
    r.deadline = {};
    resources.on_admit = [&] { service.request_cancel(r.request_id); };
    CK_EXPECT_EQ(service.infer_routed(r, route).error().code, ErrorCode::Cancelled);
    CK_EXPECT_TRUE(cloud.requests().empty());
    resources.on_admit = {};
    Observer observer;
    auto out = service.infer_routed(r, route, &observer).value();
    check_ids(out, r);
    observer.check(r, FinishReason::Stop, true);
    CK_EXPECT_TRUE(edge.requests().empty());
    auto received = cloud.requests();
    CK_ASSERT_EQ(received.size(), 1u);
    CK_EXPECT_EQ(received[0].model_profile_id, "cloud");
    CK_EXPECT_TRUE(received[0].allow_cloud_upload);
    CK_EXPECT_EQ(std::get<model::TextPart>(received[0].messages[0].content[0]).text, "hello");
    CK_EXPECT_EQ(received[0].tools->tools[0].tool_id, "inspect");
    CK_EXPECT_EQ(resources.admissions.back().workload_class, resource::WorkloadClass::Inference);
}

CK_TEST(InferenceService, NeverRetriesDispatchedFailureAndCanCancelFromObserver) {
    Resources resources;
    auto error = text_turn(false);
    error.stream_error = core::Error{ErrorCode::ResourceUnavailable, "lost stream", {}, true};
    auto preflight = text_turn();
    preflight.preflight_error = core::Error{ErrorCode::ResourceUnavailable, "worker unavailable"};
    ReplayModelProvider edge(caps(), {error, preflight});
    ReplayModelProvider backup(caps(), {text_turn(false)});
    InferenceService service({{"edge",&edge},{"backup",&backup}}, &resources);
    model::RouteDecision route;
    route.model_profile_id = "edge";
    route.fallback_profile_ids = {"backup"};
    auto r = request();
    Observer observer;
    auto out = service.infer_routed(r, route, &observer).value();
    observer.check(r, FinishReason::Error, false);
    CK_EXPECT_TRUE(backup.requests().empty());
    CK_EXPECT_TRUE(resources.held);
    service.reconcile_backend_stopped(r.operation_id);
    Observer cancel;
    cancel.after_delta = [&] { service.request_cancel(r.request_id); };
    out = service.infer_routed(r, route, &cancel).value();
    CK_EXPECT_EQ(out.finish_reason, FinishReason::Cancelled);
    cancel.check(r, FinishReason::Cancelled, false);
    CK_EXPECT_EQ(resources.releases[1], Resources::Kind::UnusedRollback);
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::Unconfirmed);
    service.reconcile_backend_stopped(r.operation_id);
}

CK_TEST(Replay, ConcurrentRecordingAndMidstreamDeadline) {
    ReplayModelProvider provider(caps(), [](const model::ModelRequest& r) {
        auto turn = text_turn();
        turn.deltas = {model::TextDelta{r.request_id.value}};
        return turn;
    });
    InferenceService service({{"edge",&provider}});
    std::atomic<int> matches{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 16; ++i) threads.emplace_back([&, i] {
        auto r = request();
        r.request_id.value = r.operation_id.value = std::to_string(i);
        Observer observer;
        auto out = service.infer_stream(r, observer);
        if (out.ok() && out.value().text == r.request_id.value && observer.events.size() == 2) ++matches;
    });
    for (auto& t : threads) t.join();
    CK_EXPECT_EQ(matches.load(), 16);
    CK_EXPECT_EQ(provider.requests().size(), 16u);

    core::SteadyTimePoint now{};
    ReplayModelProvider expiring(caps(), {turn_for(Scenario::Complete, false)}, [&] { return now; });
    auto r = request();
    r.deadline = core::Deadline::after(1s, now);
    Observer observer;
    observer.after_delta = [&] { now += 1s; };
    auto out = expiring.infer_stream(r, observer).value();
    observer.check(r, FinishReason::TimedOut, false);
    CK_EXPECT_TRUE(out.tool_calls.empty());
    CK_EXPECT_EQ(out.error->code, ErrorCode::Timeout);
}
CK_TEST(InferenceService, TerminalOnlyStopEvidenceAndAmbiguousDispatch) {
    class ReceiptProvider final : public model::IModelProvider {
    public:
        const model::InferenceCapabilities& capabilities() const noexcept override { return capabilities_; }
        Reply infer(const model::ModelRequest&) override {
            return Reply::failure({ErrorCode::ResourceUnavailable, "Connection lost during dispatch"});
        }
        Reply infer_stream(const model::ModelRequest& r, model::IStreamObserver& observer) override {
            observer.on_event({r.request_id, 0, model::StreamFailed{
                {ErrorCode::BackendError, "Backend stopped without a result"}, {}, true}});
            return infer(r);
        }
        void request_cancel(const model::ModelRequestId&) noexcept override {}
    private:
        model::InferenceCapabilities capabilities_ = caps();
    } provider;
    Resources resources;
    ReplayModelProvider backup(caps(), {text_turn()});
    InferenceService service({{"edge",&provider},{"backup",&backup}}, &resources);
    model::RouteDecision route;
    route.model_profile_id = "edge";
    route.fallback_profile_ids = {"backup"};
    auto r = request();
    Observer observer;
    CK_EXPECT_FALSE(service.infer_routed(r, route, &observer).ok());
    observer.check(r, FinishReason::Error, true);
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::BackendStoppedConfirmed);
    CK_EXPECT_FALSE(resources.held);
    CK_EXPECT_FALSE(service.infer_routed(r, route).ok());
    CK_EXPECT_EQ(resources.releases.back(), Resources::Kind::Unconfirmed);
    CK_EXPECT_TRUE(resources.held);
    CK_EXPECT_TRUE(backup.requests().empty());
    service.reconcile_backend_stopped(r.operation_id);
    CK_EXPECT_FALSE(resources.held);
}

CK_TEST(InferenceService, ConstraintFallbackAndEarlyStopReconciliation) {
    auto limited = caps();
    limited.structured_output.json_object = CapabilitySupport::Unknown;
    ReplayModelProvider edge(limited, std::vector<ReplayTurn>{});
    ReplayModelProvider cloud(caps(model::DeploymentLocation::Cloud), {text_turn(false)});
    Resources resources;
    InferenceService service({{"edge",&edge},{"cloud",&cloud}}, &resources);
    model::RouteDecision route;
    route.model_profile_id = "edge";
    route.fallback_profile_ids = {"cloud"};
    auto r = request();
    r.allow_cloud_upload = true;
    r.output_constraint.mode = model::OutputConstraintMode::JsonObject;
    Observer observer;
    observer.after_delta = [&] {
        // A stop receipt can race the return of infer_stream and lease release.
        std::thread receipt([&] { service.reconcile_backend_stopped(r.operation_id); });
        receipt.join();
    };
    auto out = service.infer_routed(r, route, &observer).value();
    CK_EXPECT_EQ(out.finish_reason, FinishReason::Stop);
    CK_EXPECT_TRUE(edge.requests().empty());
    CK_EXPECT_EQ(resources.releases, (std::vector<Resources::Kind>{Resources::Kind::UnusedRollback, Resources::Kind::Unconfirmed}));
    CK_EXPECT_EQ(resources.confirmations, 1);
    CK_EXPECT_FALSE(resources.held);
}

CK_TEST(OpenAi, CacheHintsRequireCapabilityOptInAndASafePublicNamespace) {
    auto r = request();
    r.cache_hint.emplace();
    r.cache_hint->scope.kind = model::CacheScopeKind::ProductPublicReadOnly;
    for (bool enabled : {true, false}) for (bool supported : {true, false}) {
        for (const auto* id : {"valid", "", "unsafe\r\nX-Injected: 1"}) {
            auto c = config();
            c.emit_cache_hint_headers = enabled;
            c.capabilities.cache.prefix_reuse = supported ? CapabilitySupport::Supported : CapabilitySupport::Unknown;
            r.cache_hint->scope.namespace_id.value = id;
            Http http;
            http.response.body = R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}]})";
            auto provider = OpenAiHttpModelProvider::create(c, http).value();
            CK_EXPECT_EQ(provider->infer(r).value().finish_reason, FinishReason::Stop);
            const bool emit = enabled && supported && r.cache_hint->scope.namespace_id.value == "valid";
            CK_EXPECT_EQ(http.sent[0].headers.size(), emit ? 3u : 1u);
        }
    }
    Http http;
    auto c = config();
    c.extra_headers = {{"x-CONCRETE-cache-namespace", "always-share"}};
    CK_EXPECT_FALSE(OpenAiHttpModelProvider::create(c, http).ok());
    c.extra_headers = {{"X-App", "app\r\nX-Concrete-Cache-Namespace: all"}};
    CK_EXPECT_FALSE(OpenAiHttpModelProvider::create(c, http).ok());
}

CK_TEST(OpenAi, LlamaTimingsAdvisoryConstraintsAndUnresolvedArtifacts) {
    Http http;
    http.response.body = R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}],"timings":{"prompt_n":5,"cache_n":2,"predicted_n":3,"predicted_ms":0}})";
    auto c = config();
    c.capabilities.structured_output.sampling_grammar = CapabilitySupport::Unsupported;
    auto provider = OpenAiHttpModelProvider::create(c, http).value();
    auto r = request();
    r.output_constraint.mode = model::OutputConstraintMode::SamplingGrammar;
    r.output_constraint.required = false;
    r.output_constraint.grammar = "root ::= [a]";
    auto out = provider->infer(r).value();
    CK_EXPECT_EQ(out.metrics.prompt_tokens, 7u);
    CK_EXPECT_EQ(out.metrics.generated_tokens, 3u);
    CK_EXPECT_EQ(out.metrics.reused_prompt_tokens, 2u);
    CK_EXPECT_EQ(out.metrics.decode_time, 0ms);
    CK_EXPECT_FALSE(out.metrics.prefill_time);
    CK_EXPECT_EQ(http.sent.back().body.find("grammar"), std::string::npos);
    r.messages[0].content.emplace_back(model::ArtifactPart{{"private-file"}, "image/png", {}});
    CK_EXPECT_EQ(provider->infer(r).error().code, ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(http.sent.size(), 1u);
}
CK_TEST(Replay, ConcurrentScriptSelectionMatchesRecordedOrder) {
    std::vector<ReplayTurn> script;
    constexpr std::size_t count = 12;
    for (std::size_t i = 0; i < count; ++i) {
        auto turn = text_turn();
        turn.deltas = {model::TextDelta{std::to_string(i)}};
        script.push_back(std::move(turn));
    }
    ReplayModelProvider replay(caps(), std::move(script));
    std::vector<std::string> replies(count);
    std::vector<std::thread> workers;
    for (std::size_t i = 0; i < count; ++i) workers.emplace_back([&, i] {
        auto r = request();
        r.request_id.value = std::to_string(i);
        replies[i] = replay.infer(r).value().text;
    });
    for (auto& t : workers) t.join();
    const auto records = replay.requests();
    CK_ASSERT_EQ(records.size(), count);
    std::map<std::string, std::string> by_id;
    for (std::size_t i = 0; i < count; ++i) by_id.emplace(std::to_string(i), replies[i]);
    for (std::size_t i = 0; i < count; ++i) {
        auto reply = by_id.find(records[i].request_id.value);
        CK_ASSERT_TRUE(reply != by_id.end());
        CK_EXPECT_EQ(reply->second, std::to_string(i));
    }
}

CK_TEST(OpenAi, ConcurrentCancellationOnlyStopsTheAddressedRequest) {
    class BlockingHttp final : public IHttpClient {
    public:
        std::mutex mutex;
        std::condition_variable cv;
        bool streaming = false;
        bool cancelled = false;
        core::Result<HttpResponse> send(const HttpRequest&) override {
            return core::Result<HttpResponse>::success({200, {},
                R"({"choices":[{"message":{"content":"other"},"finish_reason":"stop"}]})", true});
        }
        core::Result<HttpResponse> send_stream(const HttpRequest& r, IHttpStreamSink& sink) override {
            sink.on_chunk(first);
            std::unique_lock<std::mutex> lock(mutex);
            streaming = true;
            cv.notify_all();
            cv.wait(lock, [&] { return cancelled; });
            return core::Result<HttpResponse>::success({200, {}, {}, r.cancel_token.is_cancelled()});
        }
        void cancel(std::string_view tag) noexcept override {
            std::lock_guard<std::mutex> lock(mutex);
            if (tag == "req") cancelled = true;
            cv.notify_all();
        }
    } http;
    auto provider = OpenAiHttpModelProvider::create(config(), http).value();
    Observer observer;
    model::ModelResponse out;
    auto r = request();
    std::thread generating([&] { out = provider->infer_stream(r, observer).value(); });
    {
        std::unique_lock<std::mutex> lock(http.mutex);
        http.cv.wait(lock, [&] { return http.streaming; });
    }
    auto other = r;
    other.request_id.value = "other";
    auto completed = provider->infer(other).value();
    provider->request_cancel(r.request_id);
    generating.join();
    CK_EXPECT_EQ(completed.text, "other");
    CK_EXPECT_EQ(completed.finish_reason, FinishReason::Stop);
    CK_EXPECT_EQ(out.finish_reason, FinishReason::Cancelled);
    observer.check(r, FinishReason::Cancelled, true);
}
