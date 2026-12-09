#pragma once

#include <concrete/contracts/session/event_log.hpp>

#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>

namespace concrete::modules::session {

struct SessionRetentionPolicy {
    // A zero capacity is invalid and causes append to return InvalidArgument.
    std::optional<std::size_t> max_events_per_session{};
    // Invoked outside the store lock. The host may receive concurrent requests.
    std::function<bool(const core::SessionId&, concrete::session::SessionEventSequence)> authorize_purge{};
};

class AppendOnlySessionEventLog final : public concrete::session::ISessionEventLog {
public:
    explicit AppendOnlySessionEventLog(SessionRetentionPolicy policy = {});
    core::Result<concrete::session::SessionEventSequence> append(concrete::session::SessionEvent event) override;
    core::Result<std::vector<concrete::session::SessionEvent>> read(const concrete::session::SessionQuery& query) const override;
    core::Result<concrete::session::SessionEventSequence> latest_sequence(const core::SessionId& session_id) const override;
    core::Result<void> purge_before(const core::SessionId& session_id, concrete::session::SessionEventSequence before) override;

private:
    struct Stream {
        concrete::session::SessionEventSequence latest;
        std::deque<concrete::session::SessionEvent> records;
        // Identity tombstones outlive purged payloads so retries cannot reuse IDs.
        std::set<core::EventId> assigned_ids;
    };
    SessionRetentionPolicy policy_;
    mutable std::mutex mutex_;
    std::map<core::SessionId, Stream> sessions_;
};

}  // namespace concrete::modules::session
