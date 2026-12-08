#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/session/session_event.hpp>

#include <vector>

namespace concrete::session {

class ISessionEventLog {
public:
    virtual ~ISessionEventLog() = default;
    // Atomically assign the next per-session sequence and store the owning
    // record. Corrections append new events referencing the superseded ID.
    virtual core::Result<SessionEventSequence> append(SessionEvent event) = 0;
    // Return detached records in ascending order, applying filters before limit.
    virtual core::Result<std::vector<SessionEvent>> read(const SessionQuery& query) const = 0;
    // Zero before the first append. Sequence numbers never wrap or get reused.
    virtual core::Result<SessionEventSequence> latest_sequence(const core::SessionId& session_id) const = 0;
    // Authorized retention operation. Remove sequences strictly below the
    // boundary and preserve the latest assigned sequence even if all are purged.
    virtual core::Result<void> purge_before(const core::SessionId& session_id, SessionEventSequence before) = 0;
};

}  // namespace concrete::session
