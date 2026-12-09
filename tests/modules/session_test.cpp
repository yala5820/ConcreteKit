#include <concrete/modules/session/append_only_session_log.hpp>
#include "ck_test.hpp"

#include <algorithm>
#include <atomic>
#include <thread>

namespace {
using namespace concrete;
using namespace concrete::session;
using modules::session::AppendOnlySessionEventLog;
using modules::session::SessionRetentionPolicy;

SessionEvent event(std::string id, std::string stream = "s") {
    SessionEvent record;
    record.event_id.value = std::move(id);
    record.session_id.value = std::move(stream);
    record.sequence_no = SessionEventSequence{999};  // The store owns this field.
    record.kind = SessionEventKind::UserMessage;
    record.task_id = core::TaskId{"t"};
    record.content = core::Value::Object{{"message", "original"}};
    return record;
}

SessionQuery query() {
    SessionQuery q;
    q.session_id.value = "s";
    return q;
}

CK_TEST(Session, IdentityAndAppendOnlyCorrections) {
    AppendOnlySessionEventLog log;
    const auto q = query();
    CK_EXPECT_TRUE(log.read(q).value().empty());
    CK_EXPECT_EQ(log.latest_sequence(q.session_id).value(), SessionEventSequence{});
    CK_EXPECT_EQ(log.read({}).error().code, core::ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(log.latest_sequence({}).error().code, core::ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(log.purge_before({}, {}).error().code, core::ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(log.append(event("bad", "")).error().code, core::ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(log.append(event("")).error().code, core::ErrorCode::InvalidArgument);

    auto original = event("one");
    original.evidence_artifacts.push_back({"proof"});
    CK_EXPECT_EQ(log.append(original).value(), SessionEventSequence{1});
    CK_EXPECT_EQ(log.append(event("one", "other")).value(), SessionEventSequence{1});
    auto correction = event("change");
    correction.content = "corrected";
    correction.kind = SessionEventKind::Correction;
    CK_EXPECT_EQ(log.append(correction).error().code, core::ErrorCode::InvalidArgument);
    for (auto kind : {SessionEventKind::Correction, SessionEventKind::UserMessage}) {
        correction.kind = kind;
        for (auto invalid : {core::EventId{}, correction.event_id}) {
            correction.supersedes_event_id = invalid;
            CK_EXPECT_EQ(log.append(correction).error().code, core::ErrorCode::InvalidArgument);
        }
    }
    correction.kind = SessionEventKind::Correction;
    correction.supersedes_event_id = original.event_id;
    CK_EXPECT_EQ(log.append(correction).value(), SessionEventSequence{2});
    auto duplicate = event("one");
    duplicate.content = "replacement";
    CK_EXPECT_FALSE(log.append(duplicate).ok());
    const auto page = log.read(q).value();
    CK_ASSERT_EQ(page.size(), 2u);
    CK_EXPECT_EQ(page[0].event_id, original.event_id);
    CK_EXPECT_EQ(page[0].sequence_no, SessionEventSequence{1});
    CK_EXPECT_EQ(page[0].kind, original.kind);
    CK_EXPECT_EQ(page[0].content, original.content);
    CK_EXPECT_EQ(page[0].evidence_artifacts, original.evidence_artifacts);
    CK_EXPECT_EQ(page[1].supersedes_event_id, original.event_id);
    CK_EXPECT_EQ(page[1].content, correction.content);
    CK_EXPECT_EQ(log.latest_sequence(q.session_id).value(), SessionEventSequence{2});
    CK_EXPECT_EQ(log.latest_sequence({"other"}).value(), SessionEventSequence{1});
}

CK_TEST(Session, FiltersBeforeLimitAndDetachedOwnership) {
    AppendOnlySessionEventLog log;
    auto q = query();
    auto draft = event("1");
    log.append(draft).value();
    draft.event_id.value = "2";
    draft.redacted = true;
    log.append(draft).value();
    draft.event_id.value = "3";
    draft.redacted = false;
    draft.task_id = core::TaskId{"other"};
    log.append(draft).value();
    draft = event("4");
    log.append(draft).value();
    draft.content = "mutated caller";
    q.after_sequence = SessionEventSequence{1};
    q.task_id = core::TaskId{"t"};
    q.limit = 1;
    auto page = log.read(q).value();
    CK_ASSERT_EQ(page.size(), 1u);
    CK_EXPECT_EQ(page.front().sequence_no, SessionEventSequence{4});
    CK_EXPECT_NE(page.front().content, draft.content);
    page.front().content = "mutated page";
    CK_EXPECT_EQ(log.read(q).value().front().content, event("4").content);
    q.include_redacted = true;
    CK_EXPECT_EQ(log.read(q).value().front().sequence_no, SessionEventSequence{2});
    q.limit = 0;
    CK_EXPECT_TRUE(log.read(q).value().empty());
}

CK_TEST(Session, RetentionAndAuthorizedPurgeKeepWatermarkAndIdentity) {
    SessionRetentionPolicy policy;
    policy.max_events_per_session = 2;
    bool authorized = false;
    policy.authorize_purge = [&](const core::SessionId& id, SessionEventSequence before) {
        return authorized && id.value == "s" && before.value() >= 4;
    };
    AppendOnlySessionEventLog log(policy);
    const auto q = query();
    for (unsigned i = 1; i <= 4; ++i) {
        CK_EXPECT_EQ(log.append(event(std::to_string(i))).value(), SessionEventSequence{i});
    }
    auto page = log.read(q).value();
    CK_ASSERT_EQ(page.size(), 2u);
    CK_EXPECT_EQ(page[0].event_id.value, "3");
    CK_EXPECT_EQ(page[1].event_id.value, "4");
    CK_EXPECT_FALSE(log.append(event("1")).ok());
    CK_EXPECT_EQ(log.purge_before(q.session_id, SessionEventSequence{100}).error().code, core::ErrorCode::PermissionDenied);
    CK_EXPECT_EQ(log.read(q).value().size(), 2u);
    authorized = true;
    log.purge_before(q.session_id, SessionEventSequence{4}).value();
    page = log.read(q).value();
    CK_ASSERT_EQ(page.size(), 1u);
    CK_EXPECT_EQ(page.front().sequence_no, SessionEventSequence{4});
    log.purge_before(q.session_id, SessionEventSequence{100}).value();
    CK_EXPECT_TRUE(log.read(q).value().empty());
    CK_EXPECT_EQ(log.latest_sequence(q.session_id).value(), SessionEventSequence{4});
    CK_EXPECT_FALSE(log.append(event("4")).ok());
    CK_EXPECT_EQ(log.append(event("5")).value(), SessionEventSequence{5});
    policy.max_events_per_session = 0;
    AppendOnlySessionEventLog invalid(policy);
    CK_EXPECT_EQ(invalid.append(event("1")).error().code, core::ErrorCode::InvalidArgument);
    CK_EXPECT_EQ(invalid.latest_sequence(q.session_id).value(), SessionEventSequence{});
}

CK_TEST(Session, ConcurrentWritersReadersAndRetention) {
    AppendOnlySessionEventLog log;
    auto q = query();
    q.limit = 256;
    constexpr unsigned writers = 4, count = 160;
    std::vector<std::vector<std::uint64_t>> sequences(writers);
    std::atomic<unsigned> ready{0}, finished{0};
    std::atomic<bool> ordered{true};
    auto start = [&] {
        ++ready;
        while (ready.load() != writers + 2) std::this_thread::yield();
    };
    std::vector<std::thread> threads;
    for (unsigned w = 0; w < writers; ++w) {
        threads.emplace_back([&, w] {
            start();
            for (unsigned i = 0; i < count; ++i) {
                sequences[w].push_back(log.append(event(std::to_string(w * count + i))).value().value());
            }
            ++finished;
        });
    }
    threads.emplace_back([&] {
        start();
        do {
            const auto page = log.read(q).value();
            for (std::size_t i = 1; i < page.size(); ++i) {
                if (!(page[i-1].sequence_no < page[i].sequence_no)) ordered = false;
            }
            std::this_thread::yield();
        } while (finished.load() != writers);
    });
    threads.emplace_back([&] {
        start();
        do {
            const auto latest = log.latest_sequence(q.session_id).value().value();
            log.purge_before(q.session_id, SessionEventSequence{latest / 2}).value();
            std::this_thread::yield();
        } while (finished.load() != writers);
    });
    for (auto& thread : threads) thread.join();
    CK_EXPECT_TRUE(ordered.load());
    std::vector<std::uint64_t> all;
    for (const auto& batch : sequences) all.insert(all.end(), batch.begin(), batch.end());
    std::sort(all.begin(), all.end());
    CK_ASSERT_EQ(all.size(), writers * count);
    for (std::size_t i = 0; i < all.size(); ++i) CK_EXPECT_EQ(all[i], i + 1);
    CK_EXPECT_EQ(log.latest_sequence(q.session_id).value().value(), all.size());
}
}  // namespace
