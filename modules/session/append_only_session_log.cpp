#include <concrete/modules/session/append_only_session_log.hpp>

#include <algorithm>
#include <utility>

namespace concrete::modules::session {
using namespace concrete::session;
using core::ErrorCode;
using core::Result;

AppendOnlySessionEventLog::AppendOnlySessionEventLog(SessionRetentionPolicy policy) : policy_(std::move(policy)) {}

Result<SessionEventSequence> AppendOnlySessionEventLog::append(SessionEvent event) {
    using Sequence = Result<SessionEventSequence>;
    if (event.session_id.value.empty() || event.event_id.value.empty()) {
        return Sequence::failure({ErrorCode::InvalidArgument, "Session and event IDs must be nonempty"});
    }
    if (policy_.max_events_per_session == 0) {
        return Sequence::failure({ErrorCode::InvalidArgument, "Session retention capacity must be positive"});
    }
    if ((event.kind == SessionEventKind::Correction && !event.supersedes_event_id) ||
        (event.supersedes_event_id && (event.supersedes_event_id->value.empty() || *event.supersedes_event_id == event.event_id))) {
        return Sequence::failure({ErrorCode::InvalidArgument, "A superseded event needs a distinct nonempty ID"});
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    auto& stream = sessions_[event.session_id];
    if (stream.assigned_ids.count(event.event_id)) {
        return Sequence::failure({ErrorCode::InvalidArgument, "Duplicate event ID within session"});
    }
    const auto next = stream.latest.next();
    if (!next) return Sequence::failure({ErrorCode::BudgetExhausted, "Session sequence exhausted"});
    event.sequence_no = *next;
    // Prepare the index node before publishing the record. Merging it needs no allocation.
    std::set<core::EventId> pending{event.event_id};
    stream.records.push_back(std::move(event));
    stream.assigned_ids.merge(pending);
    stream.latest = *next;
    if (policy_.max_events_per_session && stream.records.size() > *policy_.max_events_per_session) {
        stream.records.pop_front();
    }
    return Sequence::success(*next);
}

Result<std::vector<SessionEvent>> AppendOnlySessionEventLog::read(const SessionQuery& query) const {
    using Page = Result<std::vector<SessionEvent>>;
    if (query.session_id.value.empty()) return Page::failure({ErrorCode::InvalidArgument, "Empty session ID"});
    std::vector<SessionEvent> page;
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto stream = sessions_.find(query.session_id);
    if (query.limit && stream != sessions_.end()) {
        const auto& records = stream->second.records;
        auto it = std::upper_bound(records.begin(), records.end(), query.after_sequence,
            [](SessionEventSequence cursor, const SessionEvent& event) { return cursor < event.sequence_no; });
        for (; it != records.end() && page.size() < query.limit; ++it) {
            if ((!query.task_id || it->task_id == query.task_id) && (query.include_redacted || !it->redacted)) {
                page.push_back(*it);
            }
        }
    }
    return Page::success(std::move(page));
}

Result<SessionEventSequence> AppendOnlySessionEventLog::latest_sequence(const core::SessionId& session_id) const {
    if (session_id.value.empty()) return Result<SessionEventSequence>::failure({ErrorCode::InvalidArgument, "Empty session ID"});
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(session_id);
    return Result<SessionEventSequence>::success(it == sessions_.end() ? SessionEventSequence{} : it->second.latest);
}

Result<void> AppendOnlySessionEventLog::purge_before(const core::SessionId& session_id, SessionEventSequence before) {
    if (session_id.value.empty()) return Result<void>::failure({ErrorCode::InvalidArgument, "Empty session ID"});
    if (policy_.authorize_purge && !policy_.authorize_purge(session_id, before)) {
        return Result<void>::failure({ErrorCode::PermissionDenied, "Session purge denied"});
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    const auto it = sessions_.find(session_id);
    if (it != sessions_.end()) {
        auto& records = it->second.records;
        while (!records.empty() && records.front().sequence_no < before) records.pop_front();
    }
    return Result<void>::success();
}

}  // namespace concrete::modules::session
