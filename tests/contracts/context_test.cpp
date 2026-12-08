#include <concrete/contracts/context/context_builder.hpp>

#include <concrete/contracts/core/decision.hpp>

#include "ck_test.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <tuple>
#include <utility>

using namespace concrete::context;
namespace core = concrete::core;
namespace model = concrete::model;
namespace session = concrete::session;
namespace tool = concrete::tool;

namespace {
class StateFixture final : public IStateProvider {
public:
    core::Result<EnvironmentStateSnapshot> read(const StateQuery& query) const override {
        using namespace std::chrono_literals;
        EnvironmentStateSnapshot result;
        result.captured_at = core::SystemTimePoint{10ms};
        result.state_version = EnvironmentStateVersion{2};
        for (const auto& key : query.keys) {
            if (key == "position") result.facts.emplace(key, "left");
            if (key == "temperature") {
                result.facts.emplace(key, 20);
                result.stale_keys.push_back(key);
            }
        }
        return core::Result<EnvironmentStateSnapshot>::success(std::move(result));
    }
};

class MemoryFixture final : public IMemoryStore {
public:
    core::Result<std::vector<MemoryRecord>> query(const MemoryQuery& query) const override {
        using Result = core::Result<std::vector<MemoryRecord>>;
        if (query.namespace_id.value.empty()) return Result::failure({core::ErrorCode::PermissionDenied, "unbound"});
        std::vector<MemoryRecord> records;
        for (const auto& item : records_) {
            if (records.size() == query.limit) break;
            const auto& record = item.second;
            if (record.scope == query.scope && record.namespace_id == query.namespace_id) records.push_back(record);
        }
        return Result::success(std::move(records));
    }
    core::Result<void> put(MemoryRecord record) override {
        if (record.namespace_id.value.empty()) return core::Result<void>::failure({core::ErrorCode::PermissionDenied, "unbound"});
        const Key key{record.scope, record.namespace_id, record.memory_id};
        records_.insert_or_assign(key, std::move(record));
        return core::Result<void>::success();
    }
    core::Result<void> remove(MemoryScope scope, const MemoryNamespaceId& ns, const MemoryId& id) override {
        if (ns.value.empty()) return core::Result<void>::failure({core::ErrorCode::PermissionDenied, "unbound"});
        records_.erase({scope, ns, id});
        return core::Result<void>::success();
    }
private:
    using Key = std::tuple<MemoryScope, MemoryNamespaceId, MemoryId>;
    std::map<Key, MemoryRecord> records_;
};

// Fixed test template with one token per message. An authorized session slice
// follows the stable rule; the latest non-stale position is appended last.
class ContextFixture final : public IContextBuilder {
public:
    core::Result<ContextBuildResult> build(const ContextBuildRequest& request) override {
        using Result = core::Result<ContextBuildResult>;
        if ((request.location == model::DeploymentLocation::Cloud ||
             request.capabilities.location == model::DeploymentLocation::Cloud) && !request.allow_cloud_upload) {
            return Result::failure({core::ErrorCode::PermissionDenied, "cloud projection denied"});
        }
        ContextBuildResult result;
        result.tools = request.tools.to_model_tool_set();
        result.cache_hint = request.cache_hint;
        result.messages.push_back({model::MessageRole::System, {model::TextPart{"inspect"}}, {}, {}});
        result.stable_prefix_message_count = result.messages.size();
        for (const auto& event : request.session_events) {
            const auto* text = event.content.get_if<std::string>();
            if (event.session_id == request.task.task().session_id && !event.redacted &&
                event.kind == session::SessionEventKind::UserMessage && text) {
                result.messages.push_back({model::MessageRole::User, {model::TextPart{*text}}, {}, {}});
            } else {
                ++result.dropped_history_events;
            }
        }
        if (request.environment_state && request.context_requirements == core::Value{"position"}) {
            const auto& state = *request.environment_state;
            auto pos = state.facts.find("position");
            if (pos != state.facts.end() && std::find(state.stale_keys.begin(), state.stale_keys.end(), "position") == state.stale_keys.end()) {
                if (const auto* text = pos->second.get_if<std::string>()) {
                    result.messages.push_back({model::MessageRole::User, {model::TextPart{*text}}, {}, {}});
                }
            }
        }
        result.estimated_input_tokens = result.messages.size();
        if (request.max_input_tokens && *result.estimated_input_tokens > *request.max_input_tokens) {
            return Result::failure({core::ErrorCode::BudgetExhausted, "template exceeds budget"});
        }
        return Result::success(std::move(result));
    }
};
}  // namespace

CK_TEST(ContextState, CapturesOnlyRequestedKeysAndLabelsStaleFacts) {
    StateFixture fixture;
    const IStateProvider& provider = fixture;
    auto result = provider.read({core::SessionId{"s"}, core::TaskId{"t"}, {"temperature", "unknown"}});
    CK_ASSERT_TRUE(result.ok());
    const auto& state = result.value();
    CK_EXPECT_EQ(state.state_version, EnvironmentStateVersion{2});
    CK_EXPECT_TRUE(state.captured_at > core::SystemTimePoint{});
    CK_ASSERT_EQ(state.facts.size(), 1u);
    CK_EXPECT_EQ(state.facts.begin()->first, "temperature");
    CK_ASSERT_EQ(state.stale_keys.size(), 1u);
    CK_EXPECT_EQ(state.stale_keys.front(), "temperature");
}

CK_TEST(ContextMemory, ScopeAndNamespaceConstrainEveryOperation) {
    MemoryFixture fixture;
    IMemoryStore& store = fixture;
    MemoryQuery query;
    MemoryRecord record;
    CK_EXPECT_EQ(query.scope, MemoryScope::PrivateSession);
    CK_EXPECT_EQ(record.scope, MemoryScope::PrivateSession);
    CK_EXPECT_FALSE(store.query(query).ok());
    CK_EXPECT_FALSE(store.put(record).ok());
    query.namespace_id = MemoryNamespaceId{"host/session-a"};
    record.memory_id = MemoryId{"pref"};
    record.namespace_id = query.namespace_id;
    record.content = "private A";
    CK_ASSERT_TRUE(store.put(record).ok());
    record.scope = MemoryScope::UserProfile;
    record.content = "profile";
    CK_ASSERT_TRUE(store.put(record).ok());
    record.scope = MemoryScope::PrivateSession;
    record.namespace_id = MemoryNamespaceId{"host/session-b"};
    record.content = "private B";
    CK_ASSERT_TRUE(store.put(record).ok());
    auto page = store.query(query);
    CK_ASSERT_TRUE(page.ok());
    CK_ASSERT_EQ(page.value().size(), 1u);
    CK_EXPECT_EQ(page.value().front().content, core::Value{"private A"});
    CK_ASSERT_TRUE(store.remove(query.scope, query.namespace_id, record.memory_id).ok());
    CK_EXPECT_TRUE(store.query(query).value().empty());
    query.scope = MemoryScope::UserProfile;
    auto profile = store.query(query);
    CK_ASSERT_EQ(profile.value().size(), 1u);
    CK_EXPECT_EQ(profile.value().front().content, core::Value{"profile"});
    query.scope = MemoryScope::PrivateSession;
    query.namespace_id = record.namespace_id;
    auto other = store.query(query);
    CK_ASSERT_EQ(other.value().size(), 1u);
    CK_EXPECT_EQ(other.value().front().content, core::Value{"private B"});
}

CK_TEST(ContextBuilder, ProjectsStablePrefixAndChecksBudgetAndDestination) {
    core::Task task;
    task.session_id = core::SessionId{"session"};
    ContextBuildRequest request{core::TaskSnapshot{task}};
    CK_EXPECT_FALSE(request.allow_cloud_upload || request.cache_hint || request.max_input_tokens);
    CK_EXPECT_EQ(request.location, model::DeploymentLocation::Unknown);
    CK_EXPECT_EQ(request.context_requirements.type(), core::Value::Type::Null);
    const core::InferProposal proposal{"inspect", {}, "position"};
    request.context_requirements = proposal.context_requirements;
    request.location = model::DeploymentLocation::OnDevice;
    tool::ToolDescriptor read;
    read.tool_id = "read";
    read.tool_version = "1";
    request.tools = tool::ToolSnapshot::create(core::ToolSnapshotVersion{7}, {read}).value();
    request.cache_hint.emplace();
    request.cache_hint->scope.namespace_id = model::CacheNamespaceId{"private/task"};
    session::SessionEvent event;
    event.session_id = task.session_id;
    event.kind = session::SessionEventKind::UserMessage;
    event.content = "sample?";
    request.session_events.push_back(event);
    event.redacted = true;
    request.session_events.push_back(event);
    event.redacted = false;
    event.session_id = core::SessionId{"other"};
    request.session_events.push_back(event);
    StateFixture state;
    request.environment_state = state.read({task.session_id, task.task_id, {"position"}}).value();
    ContextFixture fixture;
    IContextBuilder& builder = fixture;
    request.max_input_tokens = 3;
    const auto projection = builder.build(request);
    CK_ASSERT_TRUE(projection.ok());
    const auto& view = projection.value();
    CK_EXPECT_EQ(view.tools.tool_snapshot_version, request.tools.version());
    CK_ASSERT_EQ(view.tools.tools.size(), 1u);
    CK_EXPECT_EQ(view.tools.tools.front().tool_id, "read");
    CK_ASSERT_TRUE(view.cache_hint);
    CK_EXPECT_EQ(view.cache_hint->scope.namespace_id, request.cache_hint->scope.namespace_id);
    CK_EXPECT_TRUE(view.cache_hint->scope.require_strict_isolation);
    CK_EXPECT_EQ(view.stable_prefix_message_count, 1u);
    CK_EXPECT_EQ(view.dropped_history_events, 2u);
    CK_EXPECT_EQ(view.estimated_input_tokens, 3u);
    CK_ASSERT_EQ(view.messages.size(), 3u);
    CK_EXPECT_EQ(std::get<model::TextPart>(view.messages[2].content.front()).text, "left");
    request.max_input_tokens = 2;
    const auto too_long = builder.build(request);
    CK_ASSERT_TRUE(!too_long.ok());
    CK_EXPECT_EQ(too_long.error().code, core::ErrorCode::BudgetExhausted);
    request.environment_state->stale_keys.push_back("position");
    const auto fresh = builder.build(request);
    CK_ASSERT_TRUE(fresh.ok());
    CK_ASSERT_EQ(fresh.value().messages.size(), 2u);
    CK_EXPECT_EQ(std::get<model::TextPart>(fresh.value().messages[0].content.front()).text,
                 std::get<model::TextPart>(view.messages[0].content.front()).text);
    CK_EXPECT_EQ(std::get<model::TextPart>(fresh.value().messages[1].content.front()).text, "sample?");
    request.location = model::DeploymentLocation::Cloud;
    const auto denied = builder.build(request);
    CK_ASSERT_TRUE(!denied.ok());
    CK_EXPECT_EQ(denied.error().code, core::ErrorCode::PermissionDenied);
}
