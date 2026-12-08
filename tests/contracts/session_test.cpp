#include <concrete/contracts/session/event_log.hpp>

#include "ck_test.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

using namespace concrete::session;
namespace core = concrete::core;

namespace {
class RecordingLog final : public ISessionEventLog {
public:
    core::Result<SessionEventSequence> append(SessionEvent event) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        auto& stream = sessions_[event.session_id];
        const auto next = stream.latest.next();
        if (!next) return core::Result<SessionEventSequence>::failure({core::ErrorCode::InternalError, "sequence exhausted"});
        event.sequence_no = *next;
        stream.events.push_back(std::move(event));
        stream.latest = *next;
        return core::Result<SessionEventSequence>::success(*next);
    }
    core::Result<std::vector<SessionEvent>> read(const SessionQuery& query) const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::vector<SessionEvent> page;
        const auto it = sessions_.find(query.session_id);
        if (it != sessions_.end()) {
            for (const auto& event : it->second.events) {
                if (page.size() == query.limit) break;
                if (query.after_sequence < event.sequence_no && (!query.task_id || query.task_id == event.task_id) &&
                    (query.include_redacted || !event.redacted)) page.push_back(event);
            }
        }
        return core::Result<std::vector<SessionEvent>>::success(std::move(page));
    }
    core::Result<SessionEventSequence> latest_sequence(const core::SessionId& session) const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session);
        return core::Result<SessionEventSequence>::success(it == sessions_.end() ? SessionEventSequence{} : it->second.latest);
    }
    core::Result<void> purge_before(const core::SessionId& session, SessionEventSequence before) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session);
        if (it != sessions_.end()) {
            auto& events = it->second.events;
            events.erase(std::remove_if(events.begin(), events.end(), [before](const SessionEvent& event) {
                return event.sequence_no < before;
            }), events.end());
        }
        return core::Result<void>::success();
    }
private:
    struct Stream { SessionEventSequence latest; std::vector<SessionEvent> events; };
    mutable std::mutex mutex_;
    std::map<core::SessionId, Stream> sessions_;
};

SessionEvent message(const core::SessionId& session, std::string id) {
    SessionEvent event;
    event.session_id = session;
    event.event_id = core::EventId{std::move(id)};
    event.task_id = core::TaskId{"task"};
    event.kind = SessionEventKind::UserMessage;
    event.content = "left";
    return event;
}
}  // namespace

CK_TEST(SessionLog, DetachedPagesAndAppendOnlyCorrections) {
    static_assert(!std::is_same_v<SessionEventSequence, core::GoalRevision>);
    RecordingLog store;
    ISessionEventLog& log = store;
    SessionQuery query;
    query.session_id = core::SessionId{"s"};
    CK_EXPECT_FALSE(query.include_redacted);
    const auto draft = message(query.session_id, "original");
    CK_EXPECT_FALSE(draft.redacted);
    CK_ASSERT_TRUE(log.append(draft).ok());
    auto private_note = message(query.session_id, "private");
    private_note.redacted = true;
    CK_ASSERT_TRUE(log.append(private_note).ok());
    auto other_task = message(query.session_id, "other");
    other_task.task_id = core::TaskId{"other-task"};
    CK_ASSERT_TRUE(log.append(other_task).ok());
    auto correction = message(query.session_id, "correction");
    correction.kind = SessionEventKind::Correction;
    correction.supersedes_event_id = draft.event_id;
    correction.content = "right";
    CK_ASSERT_TRUE(log.append(correction).ok());
    auto page = log.read(query);
    CK_ASSERT_TRUE(page.ok());
    CK_ASSERT_EQ(page.value().size(), 3u);
    CK_EXPECT_EQ(page.value().front().content, core::Value{"left"});
    CK_EXPECT_EQ(page.value().back().supersedes_event_id, draft.event_id);
    page.value().back().content = "modified reader copy";
    query.task_id = draft.task_id;
    query.after_sequence = SessionEventSequence{1};
    query.limit = 1;
    page = log.read(query);
    CK_ASSERT_TRUE(page.ok());
    CK_ASSERT_EQ(page.value().size(), 1u);
    CK_EXPECT_EQ(page.value().front().sequence_no, SessionEventSequence{4});
    CK_EXPECT_EQ(page.value().front().content, core::Value{"right"});
    query.include_redacted = true;
    page = log.read(query);
    CK_ASSERT_TRUE(page.ok());
    CK_ASSERT_EQ(page.value().size(), 1u);
    CK_EXPECT_EQ(page.value().front().sequence_no, SessionEventSequence{2});
    query.limit = 0;
    CK_EXPECT_TRUE(log.read(query).value().empty());
}

CK_TEST(SessionLog, PurgePreservesSessionHighWaterMark) {
    RecordingLog store;
    ISessionEventLog& log = store;
    SessionQuery query;
    query.session_id = core::SessionId{"a"};
    const core::SessionId other{"b"};
    CK_EXPECT_EQ(log.latest_sequence(query.session_id).value(), SessionEventSequence{});
    CK_EXPECT_EQ(log.append(message(query.session_id, "a1")).value(), SessionEventSequence{1});
    CK_EXPECT_EQ(log.append(message(query.session_id, "a2")).value(), SessionEventSequence{2});
    CK_EXPECT_EQ(log.append(message(other, "b1")).value(), SessionEventSequence{1});
    CK_ASSERT_TRUE(log.purge_before(query.session_id, SessionEventSequence{2}).ok());
    const auto page = log.read(query);
    CK_ASSERT_TRUE(page.ok());
    CK_ASSERT_EQ(page.value().size(), 1u);
    CK_EXPECT_EQ(page.value().front().sequence_no, SessionEventSequence{2});
    CK_ASSERT_TRUE(log.purge_before(query.session_id, SessionEventSequence{99}).ok());
    CK_EXPECT_TRUE(log.read(query).value().empty());
    CK_EXPECT_EQ(log.latest_sequence(query.session_id).value(), SessionEventSequence{2});
    CK_EXPECT_EQ(log.append(message(query.session_id, "a3")).value(), SessionEventSequence{3});
    query.session_id = other;
    CK_EXPECT_EQ(log.read(query).value().size(), 1u);
    CK_EXPECT_EQ(log.latest_sequence(other).value(), SessionEventSequence{1});
}

CK_TEST(SessionLog, ConcurrentAppendersProduceAnOrderedStream) {
    RecordingLog store;
    ISessionEventLog& log = store;
    SessionQuery query;
    query.session_id = core::SessionId{"shared"};
    auto write = [&](std::string prefix) {
        for (unsigned i = 0; i < 16; ++i) log.append(message(query.session_id, prefix + std::to_string(i))).value();
    };
    std::thread first(write, "a");
    std::thread second(write, "b");
    first.join();
    second.join();
    const auto page = log.read(query);
    CK_ASSERT_TRUE(page.ok());
    CK_ASSERT_EQ(page.value().size(), 32u);
    for (std::size_t i = 0; i < page.value().size(); ++i) {
        CK_EXPECT_EQ(page.value()[i].sequence_no, SessionEventSequence{i + 1});
    }
}
