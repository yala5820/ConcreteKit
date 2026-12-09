#include <concrete/modules/context/default_context_builder.hpp>
#include "ck_test.hpp"

#include <algorithm>
#include <limits>
#include <locale>

namespace {
using namespace concrete;
using namespace concrete::context;
using namespace concrete::modules::context;
using core::Value;
using Kind = session::SessionEventKind;
using Role = model::MessageRole;
using Support = model::CapabilitySupport;
using Location = model::DeploymentLocation;
using Scope = model::CacheScopeKind;

ContextBuildRequest request() {
    core::Task task;
    task.session_id.value = "s";
    task.goal.objective = "inspect station";
    task.goal.constraints = "ask first";
    task.goal.completion_criteria = "inspection recorded";
    task.goal_revision = core::GoalRevision{3};
    return ContextBuildRequest{core::TaskSnapshot{task}};
}

tool::ToolSnapshot tools() {
    tool::ToolDescriptor z;
    z.tool_id = "zulu";
    z.tool_version = "v1";
    z.description = "Inspect 漢字";
    z.input_schema = Value::Object{{"z", 7.5}, {"a", Value::Array{true, nullptr, "a\"\n"}}};
    auto a = z;
    a.tool_id = "alpha";
    a.tool_version = "v2";
    return tool::ToolSnapshot::create(core::ToolSnapshotVersion{19}, {z, a}).value();
}

session::SessionEvent event(unsigned seq, Kind kind, Value body) {
    session::SessionEvent e;
    e.session_id.value = "s";
    e.event_id.value = "e" + std::to_string(seq);
    e.sequence_no = session::SessionEventSequence{seq};
    e.kind = kind;
    e.content = std::move(body);
    return e;
}

std::string text_of(const model::Message& msg) {
    std::string result;
    for (const auto& part : msg.content) {
        if (const auto* text = std::get_if<model::TextPart>(&part)) result += text->text + "\n";
    }
    return result;
}
std::string transcript(const ContextBuildResult& result) {
    std::string text;
    for (const auto& m : result.messages) text += text_of(m);
    return text;
}
bool contains(const std::string& text, const std::string& fragment) { return text.find(fragment) != std::string::npos; }

void same_message(const model::Message& a, const model::Message& b) {
    CK_EXPECT_EQ(a.role, b.role);
    CK_EXPECT_EQ(a.tool_call_id, b.tool_call_id);
    CK_ASSERT_EQ(a.content.size(), b.content.size());
    for (std::size_t i = 0; i < a.content.size(); ++i) {
        CK_ASSERT_EQ(a.content[i].index(), b.content[i].index());
        if (const auto* text = std::get_if<model::TextPart>(&a.content[i])) {
            CK_EXPECT_EQ(text->text, std::get<model::TextPart>(b.content[i]).text);
        } else {
            const auto& left = std::get<model::ArtifactPart>(a.content[i]);
            const auto& right = std::get<model::ArtifactPart>(b.content[i]);
            CK_EXPECT_EQ(left.artifact_id, right.artifact_id);
            CK_EXPECT_EQ(left.description, right.description);
            CK_EXPECT_EQ(left.media_type, right.media_type);
        }
    }
    CK_ASSERT_EQ(a.tool_calls.size(), b.tool_calls.size());
    for (std::size_t i = 0; i < a.tool_calls.size(); ++i) {
        CK_EXPECT_EQ(a.tool_calls[i].call_id, b.tool_calls[i].call_id);
        CK_EXPECT_EQ(a.tool_calls[i].tool_id, b.tool_calls[i].tool_id);
        CK_EXPECT_EQ(a.tool_calls[i].arguments, b.tool_calls[i].arguments);
        CK_EXPECT_EQ(a.tool_calls[i].raw_arguments, b.tool_calls[i].raw_arguments);
    }
}

void same_tools(const model::ModelToolSet& a, const model::ModelToolSet& b) {
    CK_EXPECT_EQ(a.tool_snapshot_version, b.tool_snapshot_version);
    CK_ASSERT_EQ(a.tools.size(), b.tools.size());
    for (std::size_t i = 0; i < a.tools.size(); ++i) {
        CK_EXPECT_EQ(a.tools[i].tool_id, b.tools[i].tool_id);
        CK_EXPECT_EQ(a.tools[i].tool_version, b.tools[i].tool_version);
        CK_EXPECT_EQ(a.tools[i].description, b.tools[i].description);
        CK_EXPECT_EQ(a.tools[i].input_schema, b.tools[i].input_schema);
    }
}

struct CommaDecimal : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
};

CK_TEST(Context, DeterministicPrefixAndFrozenTools) {
    auto r = request();
    r.tools = tools();
    r.capabilities.structured_output.native_tool_calling = Support::Unsupported;
    r.cache_hint.emplace();
    r.cache_hint->scope = {Scope::AuthorizedSession, {"trusted"}, true};
    r.cache_hint->compatibility_tag = "backend-v1";
    r.cache_hint->session_affinity = core::SessionId{"s"};
    r.cache_hint->retention = model::RetentionClass::Session;
    r.session_events = {event(1, Kind::UserMessage, "hello")};
    r.inference_purpose = "first step";
    r.context_requirements = Value::Object{{"b", 1}, {"a", 2}};
    r.environment_state.emplace();
    r.environment_state->facts["station"] = 3;
    DefaultContextBuilderConfig cfg;
    cfg.system_prompt = "System rule";
    cfg.static_knowledge_blocks = {"Knowledge one", "Knowledge two"};
    DefaultContextBuilder builder(cfg);
    const auto original = builder.build(r).value();
    const auto previous_locale = std::locale::global(std::locale(std::locale::classic(), new CommaDecimal));
    const auto again = builder.build(r).value();
    std::locale::global(previous_locale);
    CK_ASSERT_EQ(original.stable_prefix_message_count, 1u);
    CK_EXPECT_EQ(again.stable_prefix_message_count, original.stable_prefix_message_count);
    CK_EXPECT_EQ(again.estimated_input_tokens, original.estimated_input_tokens);
    CK_EXPECT_EQ(again.dropped_history_events, 0u);
    CK_ASSERT_EQ(original.messages.size(), again.messages.size());
    for (std::size_t i = 0; i < original.messages.size(); ++i) same_message(original.messages[i], again.messages[i]);
    same_tools(original.tools, r.tools.to_model_tool_set());
    same_tools(again.tools, original.tools);
    CK_ASSERT_TRUE(original.cache_hint && again.cache_hint);
    for (const auto* hint : {&*original.cache_hint, &*again.cache_hint}) {
        CK_EXPECT_EQ(hint->scope.kind, r.cache_hint->scope.kind);
        CK_EXPECT_EQ(hint->scope.namespace_id, r.cache_hint->scope.namespace_id);
        CK_EXPECT_TRUE(hint->scope.require_strict_isolation);
        CK_EXPECT_EQ(hint->retention, r.cache_hint->retention);
        CK_EXPECT_EQ(hint->compatibility_tag, r.cache_hint->compatibility_tag);
        CK_EXPECT_EQ(hint->session_affinity, r.cache_hint->session_affinity);
    }
    const auto prefix = text_of(original.messages.front());
    CK_EXPECT_EQ(original.messages.front().role, Role::System);
    CK_EXPECT_TRUE(contains(prefix, "System rule\n\nKnowledge one\n\nKnowledge two"));
    CK_EXPECT_TRUE(contains(prefix, "Inspect 漢字"));
    CK_EXPECT_TRUE(contains(prefix, R"({"a":[true,null,"a\"\u000a"],"z":7.5})"));
    CK_EXPECT_TRUE(prefix.find("zulu") < prefix.find("alpha"));
    CK_EXPECT_FALSE(contains(prefix, "first step"));
    for (int change = 0; change < 3; ++change) {
        if (change == 0) r.environment_state->facts["station"] = 4;
        if (change == 1) r.inference_purpose = "next step";
        if (change == 2) r.session_events.push_back(event(2, Kind::AssistantMessage, "acknowledged"));
        const auto changed = builder.build(r).value();
        CK_EXPECT_EQ(changed.stable_prefix_message_count, 1u);
        same_message(changed.messages.front(), original.messages.front());
        CK_EXPECT_NE(transcript(changed), transcript(original));
    }
    cfg.system_prompt.clear();
    cfg.static_knowledge_blocks.clear();
    cfg.render_tools_in_prompt_when_unsupported = false;
    CK_EXPECT_EQ(DefaultContextBuilder(cfg).build(r).value().stable_prefix_message_count, 0u);
    r.capabilities.structured_output.native_tool_calling = Support::Supported;
    const auto native = builder.build(r).value();
    CK_EXPECT_FALSE(contains(text_of(native.messages.front()), "zulu"));
    same_tools(native.tools, original.tools);
}

CK_TEST(Context, FilterThenCompactThenAppendCorrections) {
    auto r = request();
    auto original = event(5, Kind::UserMessage, "original turn");
    auto correction = event(6, Kind::Correction, "corrected turn");
    correction.supersedes_event_id = original.event_id;
    auto hidden = event(7, Kind::SummaryAnchor, "hidden anchor");
    hidden.redacted = true;
    auto foreign = event(8, Kind::SummaryAnchor, "foreign anchor");
    foreign.session_id.value = "elsewhere";
    r.session_events = {correction, hidden, event(3, Kind::AssistantMessage, "old turn"), original,
        foreign, event(1, Kind::SummaryAnchor, "first anchor"), event(4, Kind::SummaryAnchor, "active summary"),
        event(9, Kind::ErrorRecord, "latest error"), event(10, Kind::SystemNotice, "notice"),
        event(10, Kind::ObservationNote, "observation")};
    const auto result = DefaultContextBuilder{}.build(r).value();
    CK_EXPECT_EQ(result.dropped_history_events, 4u);
    CK_ASSERT_EQ(result.messages.size(), 7u);
    CK_EXPECT_TRUE(contains(text_of(result.messages[0]), "active summary"));
    CK_EXPECT_EQ(text_of(result.messages[1]), "original turn\n");
    CK_EXPECT_TRUE(contains(text_of(result.messages[2]), "e5"));
    CK_EXPECT_TRUE(contains(text_of(result.messages[2]), "corrected turn"));
    CK_EXPECT_TRUE(contains(text_of(result.messages[3]), "latest error"));
    CK_EXPECT_EQ(result.messages[4].role, Role::System);
    CK_EXPECT_TRUE(contains(text_of(result.messages[5]), "observation"));
    const auto text = transcript(result);
    for (auto dropped : {"old turn", "first anchor", "hidden anchor", "foreign anchor"}) CK_EXPECT_FALSE(contains(text, dropped));
    for (auto goal : {"inspect station", "ask first", "inspection recorded", "\"goal_revision\":3"}) {
        CK_EXPECT_TRUE(contains(text_of(result.messages.back()), goal));
    }
}

class UnitEstimator final : public ITokenEstimator {
public:
    std::uint64_t estimate_message(const model::Message&) const noexcept override { return 1; }
    std::uint64_t estimate_tools(const model::ModelToolSet& set) const noexcept override { return set.tools.size(); }
};

CK_TEST(Context, AllBudgetCeilingsAndExactDropCounts) {
    UnitEstimator estimator;
    DefaultContextBuilderConfig cfg;
    cfg.system_prompt = "fixed";
    cfg.reserve_output_tokens = 4;
    cfg.token_estimator = &estimator;
    DefaultContextBuilder builder(cfg);
    auto r = request();
    r.tools = tools();
    for (unsigned i = 1; i <= 4; ++i) r.session_events.push_back(event(i, Kind::UserMessage, std::to_string(i)));
    auto check = [&](std::size_t kept) {
        const auto result = builder.build(r).value();
        CK_EXPECT_EQ(result.estimated_input_tokens, 4u + kept);
        CK_EXPECT_EQ(result.dropped_history_events, 4u - kept);
        CK_ASSERT_EQ(result.messages.size(), 2u + kept);
        if (kept) CK_EXPECT_EQ(text_of(result.messages[1]), std::to_string(5 - kept) + "\n");
        same_tools(result.tools, r.tools.to_model_tool_set());
    };
    r.capabilities.context_window_tokens = 10;
    check(2);
    r.capabilities.max_output_tokens = 2;
    check(4);
    r.max_input_tokens = 7;
    check(3);
    auto task = r.task.task();
    task.budget.input_tokens = 8;
    task.usage.input_tokens = 3;
    r.task = core::TaskSnapshot{task};
    check(1);
    task.budget.total_tokens = 9;
    task.usage.output_tokens = 2;
    r.task = core::TaskSnapshot{task};
    check(0);
    r.max_input_tokens = 3;
    CK_EXPECT_EQ(builder.build(r).error().code, core::ErrorCode::BudgetExhausted);
    r.max_input_tokens.reset();
    r.capabilities.context_window_tokens = 1;
    CK_EXPECT_EQ(builder.build(r).error().code, core::ErrorCode::BudgetExhausted);
}

CK_TEST(Context, CloudAuthorizationStaleFactsAndNestedRedaction) {
    auto r = request();
    r.capabilities.location = Location::Cloud;
    r.environment_state.emplace();
    r.environment_state->facts = {{"station", "online"}, {"battery", "stale-reading"}, {"secret", "private-value"},
        {"sensors", Value::Array{Value::Object{{"secret", "nested-private"}, {"rpm", 33}}}}};
    r.environment_state->stale_keys = {"battery", "missing", "battery", "hidden-key"};
    DefaultContextBuilderConfig cfg;
    cfg.cloud_redacted_fact_keys = {"secret", "hidden-key"};
    DefaultContextBuilder builder(cfg);
    for (const bool task_allows : {false, true}) {
        auto task = r.task.task();
        task.allow_cloud_upload = task_allows;
        r.task = core::TaskSnapshot{task};
        for (const bool request_allows : {false, true}) {
            r.allow_cloud_upload = request_allows;
            if (request_allows && task_allows) continue;
            CK_EXPECT_EQ(builder.build(r).error().code, core::ErrorCode::PermissionDenied);
        }
    }
    const auto text = transcript(builder.build(r).value());
    CK_EXPECT_TRUE(contains(text, "Fresh fact \"station\"\nonline"));
    CK_EXPECT_TRUE(contains(text, "Stale keys requiring revalidation\n[\"battery\",\"missing\"]"));
    CK_EXPECT_TRUE(contains(text, "\"rpm\":33"));
    for (auto secret : {"stale-reading", "private-value", "nested-private", "hidden-key", "Fresh fact \"battery\""}) {
        CK_EXPECT_FALSE(contains(text, secret));
    }
    r.location = Location::OnDevice;
    r.allow_cloud_upload = false;
    CK_EXPECT_TRUE(contains(transcript(builder.build(r).value()), "nested-private"));
    r.capabilities.location = Location::OnDevice;
    r.location = Location::Cloud;
    CK_EXPECT_EQ(builder.build(r).error().code, core::ErrorCode::PermissionDenied);
}

CK_TEST(Context, CacheHintOnlyNarrowsHostAuthority) {
    DefaultContextBuilderConfig cfg;
    cfg.system_prompt = "fixed";
    DefaultContextBuilder builder(cfg);
    auto r = request();
    CK_EXPECT_FALSE(builder.build(r).value().cache_hint);
    r.cache_hint.emplace();
    r.cache_hint->session_affinity = core::SessionId{"affinity"};
    r.cache_hint->retention = model::RetentionClass::HighFrequencyPublic;
    r.cache_hint->compatibility_tag = "weights+template";
    r.capabilities.cache.session_affinity = Support::Unsupported;
    r.capabilities.cache.cache_retention_hints = Support::Unsupported;
    for (auto kind : {Scope::PrivateTask, Scope::AuthorizedSession, Scope::ProductPublicReadOnly}) {
        for (bool strict : {true, false}) {
            r.cache_hint->scope = {kind, {"host-issued"}, strict};
            auto hint = builder.build(r).value().cache_hint;
            CK_ASSERT_TRUE(hint);
            CK_EXPECT_EQ(hint->scope.kind, kind);
            CK_EXPECT_EQ(hint->scope.namespace_id.value, "host-issued");
            CK_EXPECT_EQ(hint->scope.require_strict_isolation, strict);
            CK_EXPECT_FALSE(hint->session_affinity);
            CK_EXPECT_EQ(hint->retention, model::RetentionClass::Default);
            CK_EXPECT_EQ(hint->compatibility_tag, r.cache_hint->compatibility_tag);
            r.cache_hint->scope.namespace_id = {};
            CK_EXPECT_EQ(builder.build(r).value().cache_hint.has_value(), kind == Scope::PrivateTask);
        }
    }
    r.cache_hint->scope = {Scope::ProductPublicReadOnly, {"public"}, true};
    CK_EXPECT_FALSE(DefaultContextBuilder{}.build(r).value().cache_hint);
    r.capabilities.cache.physical_prefix_sharing = Support::Unsupported;
    CK_EXPECT_FALSE(builder.build(r).value().cache_hint);
    r.cache_hint->scope.kind = Scope::PrivateTask;
    r.capabilities.cache.prefix_reuse = Support::Unsupported;
    CK_EXPECT_FALSE(builder.build(r).value().cache_hint);
}

CK_TEST(Context, NativeToolPairingAndTextFallbacks) {
    auto r = request();
    r.tools = tools();
    r.session_events = {
        event(1, Kind::ToolProposal, Value::Object{{"call_id", "c"}, {"tool_id", "zulu"}, {"arguments", Value::Object{{"a", 1}}}}),
        event(2, Kind::ToolReceipt, Value::Object{{"tool_call_id", "c"}, {"result", "ok"}}),
        event(3, Kind::ToolReceipt, Value::Object{{"call_id", "unknown"}}),
        event(4, Kind::ToolProposal, Value::Object{{"tool_id", "alpha"}})};
    UnitEstimator estimator;
    DefaultContextBuilderConfig cfg;
    cfg.token_estimator = &estimator;
    DefaultContextBuilder builder(cfg);
    r.capabilities.structured_output.native_tool_calling = Support::Supported;
    const auto native = builder.build(r).value();
    CK_ASSERT_EQ(native.messages.size(), 5u);
    CK_EXPECT_EQ(native.messages[0].role, Role::Assistant);
    CK_ASSERT_EQ(native.messages[0].tool_calls.size(), 1u);
    const auto& call = native.messages[0].tool_calls.front();
    CK_EXPECT_EQ(call.call_id, "c");
    CK_EXPECT_EQ(call.tool_id, "zulu");
    CK_EXPECT_EQ(call.arguments, Value(Value::Object{{"a", 1}}));
    CK_EXPECT_EQ(call.raw_arguments, "{\"a\":1}");
    CK_EXPECT_EQ(native.messages[1].role, Role::Tool);
    CK_EXPECT_EQ(native.messages[1].tool_call_id, call.call_id);
    CK_EXPECT_EQ(native.messages[2].role, Role::User);
    CK_EXPECT_FALSE(native.messages[2].tool_call_id);
    CK_EXPECT_TRUE(native.messages[3].tool_calls.empty());
    r.max_input_tokens = 6;
    const auto trimmed = builder.build(r).value();
    CK_EXPECT_EQ(trimmed.dropped_history_events, 1u);
    CK_EXPECT_EQ(trimmed.messages.front().role, Role::User);
    CK_EXPECT_FALSE(trimmed.messages.front().tool_call_id);
    CK_EXPECT_TRUE(contains(text_of(trimmed.messages.front()), "ok"));
    r.max_input_tokens.reset();
    r.capabilities.structured_output.native_tool_calling = Support::Unsupported;
    const auto fallback = builder.build(r).value();
    CK_EXPECT_EQ(fallback.stable_prefix_message_count, 1u);
    CK_EXPECT_EQ(fallback.messages[1].role, Role::Assistant);
    CK_EXPECT_TRUE(fallback.messages[1].tool_calls.empty());
    CK_EXPECT_TRUE(contains(text_of(fallback.messages[1]), "\"arguments\":{\"a\":1}"));
    CK_EXPECT_EQ(fallback.messages[2].role, Role::User);
    same_tools(fallback.tools, native.tools);
}

CK_TEST(Context, MediaAndOutputCapabilities) {
    auto r = request();
    const Value img = Value::Object{{"media_type", "Image/PNG"}, {"artifact_id", "frame"}, {"description", "station camera"}};
    const Value audio = Value::Object{{"media_type", "audio/wav"}, {"artifact_id", "clip"}, {"description", "spoken reading"}};
    r.session_events = {event(1, Kind::UserMessage, Value::Array{"review", img, audio})};
    r.session_events[0].evidence_artifacts.push_back({"opaque-proof"});
    r.capabilities.vision_input = Support::Unsupported;
    r.capabilities.audio_input = Support::Supported;
    r.output_constraint.mode = model::OutputConstraintMode::JsonSchema;
    r.output_constraint.schema = Value::Object{{"type", "number"}};
    r.capabilities.structured_output.json_schema_subset = Support::Unsupported;
    DefaultContextBuilder builder;
    const auto first = builder.build(r).value();
    const auto& parts = first.messages.front().content;
    CK_ASSERT_EQ(parts.size(), 4u);
    CK_EXPECT_TRUE(contains(text_of(first.messages.front()), "station camera"));
    CK_ASSERT_TRUE(std::holds_alternative<model::ArtifactPart>(parts[2]));
    CK_EXPECT_EQ(std::get<model::ArtifactPart>(parts[2]).artifact_id.value, "clip");
    CK_EXPECT_TRUE(contains(text_of(first.messages.front()), "opaque-proof"));
    CK_EXPECT_TRUE(contains(transcript(first), "{\"type\":\"number\"}"));
    r.capabilities.vision_input = Support::Supported;
    r.capabilities.audio_input = Support::Unsupported;
    r.capabilities.structured_output.json_schema_subset = Support::Supported;
    const auto second = builder.build(r).value();
    CK_ASSERT_TRUE(std::holds_alternative<model::ArtifactPart>(second.messages.front().content[1]));
    CK_EXPECT_TRUE(contains(transcript(second), "spoken reading"));
    CK_EXPECT_FALSE(contains(transcript(second), "{\"type\":\"number\"}"));
    r.output_constraint.mode = model::OutputConstraintMode::SamplingGrammar;
    r.output_constraint.grammar = "root ::= digit";
    CK_EXPECT_TRUE(contains(transcript(builder.build(r).value()), r.output_constraint.grammar));
    r.output_constraint.mode = model::OutputConstraintMode::JsonObject;
    CK_EXPECT_TRUE(contains(transcript(builder.build(r).value()), "JSON object"));
}

MemoryRecord memory(MemoryScope scope, std::string ns, std::string id, std::string text) {
    MemoryRecord record;
    record.scope = scope;
    record.namespace_id.value = std::move(ns);
    record.memory_id.value = std::move(id);
    record.content = std::move(text);
    return record;
}

CK_TEST(Context, AuthorizedMemoriesInPriorityOrderAndUtf8Compaction) {
    auto r = request();
    r.memory_records = {
        memory(MemoryScope::DomainShared, "org", "x", "domain knowledge"),
        memory(MemoryScope::PrivateSession, "foreign", "a", "wrong session"),
        memory(MemoryScope::UserProfile, "", "b", "missing namespace"),
        memory(MemoryScope::PrivateSession, "s", "z", "private last"),
        memory(MemoryScope::UserProfile, "u", "a", "profile knowledge"),
        memory(MemoryScope::PrivateSession, "s", "a", "private first")};
    r.session_events = {event(1, Kind::UserMessage, "first event"), event(2, Kind::AssistantMessage, "second event")};
    UnitEstimator units;
    DefaultContextBuilderConfig cfg;
    cfg.token_estimator = &units;
    DefaultContextBuilder builder(cfg);
    const auto full = transcript(builder.build(r).value());
    CK_EXPECT_FALSE(contains(full, "wrong session"));
    CK_EXPECT_FALSE(contains(full, "missing namespace"));
    CK_EXPECT_TRUE(full.find("private first") < full.find("private last"));
    CK_EXPECT_TRUE(full.find("private last") < full.find("profile knowledge"));
    CK_EXPECT_TRUE(full.find("profile knowledge") < full.find("domain knowledge"));
    r.max_input_tokens = 6;
    const auto one_history = builder.build(r).value();
    CK_EXPECT_EQ(one_history.dropped_history_events, 1u);
    CK_EXPECT_TRUE(contains(transcript(one_history), "domain knowledge"));
    CK_EXPECT_TRUE(contains(transcript(one_history), "second event"));
    r.max_input_tokens = 4;
    const auto trim_memory = builder.build(r).value();
    CK_EXPECT_EQ(trim_memory.dropped_history_events, 2u);
    CK_EXPECT_FALSE(contains(transcript(trim_memory), "domain knowledge"));
    CK_EXPECT_TRUE(contains(transcript(trim_memory), "profile knowledge"));

    CharBudgetTokenEstimator bytes(1, 0, 0, 0);
    cfg.token_estimator = &bytes;
    DefaultContextBuilder compact(cfg);
    r = request();
    const auto minimum = *compact.build(r).value().estimated_input_tokens;
    const std::string glyph = "雪";
    for (unsigned i = 0; i < 80; ++i) r.inference_purpose += glyph;
    r.max_input_tokens = minimum + std::string("Inference purpose\n").size() + 8 + std::string(" [truncated]").size();
    r.session_events = {event(1, Kind::UserMessage, "old")};
    const auto limited = compact.build(r).value();
    CK_EXPECT_EQ(limited.dropped_history_events, 1u);
    CK_ASSERT_EQ(limited.messages.size(), 2u);
    CK_EXPECT_EQ(text_of(limited.messages.back()), "Inference purpose\n雪雪 [truncated]\n");
    CK_EXPECT_EQ(limited.estimated_input_tokens, *r.max_input_tokens - 2);
    CK_EXPECT_TRUE(contains(text_of(limited.messages.front()), "ask first"));
}

CK_TEST(Context, Utf8ProjectionPreservesValidTextAndRepairsMalformedBytes) {
    auto r = request();
    auto task = r.task.task();
    task.goal.objective = std::string(u8"inspect 雪") + char(0xff);
    r.task = core::TaskSnapshot{task};
    r.session_events = {event(1, Kind::UserMessage, std::string("broken ") + char(0xe2))};
    const auto text = transcript(DefaultContextBuilder{}.build(r).value());
    CK_EXPECT_TRUE(contains(text, u8"inspect 雪\uFFFD"));
    CK_EXPECT_TRUE(contains(text, u8"broken \uFFFD"));
}

class HugeHistoryEstimator final : public ITokenEstimator {
public:
    std::uint64_t estimate_message(const model::Message& m) const noexcept override {
        return m.role == Role::Assistant ? std::numeric_limits<std::uint64_t>::max() : 1;
    }
    std::uint64_t estimate_tools(const model::ModelToolSet&) const noexcept override { return 0; }
};

CK_TEST(Context, ExtremeAndDefaultEstimates) {
    auto r = request();
    HugeHistoryEstimator huge;
    DefaultContextBuilderConfig cfg;
    cfg.token_estimator = &huge;
    r.session_events = {event(1, Kind::AssistantMessage, "huge"), event(2, Kind::AssistantMessage, "huge"),
                        event(3, Kind::UserMessage, "retained")};
    const auto trimmed = DefaultContextBuilder(cfg).build(r).value();
    CK_EXPECT_EQ(trimmed.dropped_history_events, 2u);
    CK_EXPECT_EQ(trimmed.estimated_input_tokens, 2u);
    model::Message m{Role::User, {model::TextPart{"abcde"}}, {}, {}};
    CharBudgetTokenEstimator estimator;
    CK_EXPECT_EQ(estimator.estimate_message(m), 6u);
    m.content.push_back(model::ArtifactPart{{"id"}, "image/png", {}});
    CK_EXPECT_EQ(estimator.estimate_message(m), 40u);
    CharBudgetTokenEstimator zero(0, 0, 0, 0);
    CK_EXPECT_EQ(zero.estimate_message(m), 16u);
    CK_EXPECT_EQ(estimator.estimate_tools({}), 0u);
    model::ModelToolSet one{{}, {{"t", "desc", Value::Object{}, "v"}}};
    CK_EXPECT_EQ(estimator.estimate_tools(one), 10u);

    r.tools = tools();
    const auto full = DefaultContextBuilder{}.build(r).value();
    auto cost = estimator.estimate_tools(full.tools);
    for (const auto& message : full.messages) cost += estimator.estimate_message(message);
    CK_EXPECT_EQ(full.estimated_input_tokens, cost);
}
}  // namespace
