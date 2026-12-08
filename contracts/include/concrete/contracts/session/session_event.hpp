#pragma once

#include <concrete/contracts/core/ids.hpp>
#include <concrete/contracts/core/time.hpp>
#include <concrete/contracts/core/value.hpp>

#include <cstddef>
#include <optional>
#include <vector>

namespace concrete::session {

using SessionEventSequence = core::Revision<struct SessionEventSequenceTag>;

enum class SessionEventKind {
    UserMessage, AssistantMessage, ToolProposal, ToolReceipt, ObservationNote,
    SummaryAnchor, Correction, ErrorRecord, SystemNotice
};

struct SessionEvent {
    core::EventId event_id;
    SessionEventSequence sequence_no;  // Assigned by the log on append.
    core::SessionId session_id;
    std::optional<core::TaskId> task_id;
    std::optional<core::GoalRevision> goal_revision;
    std::optional<core::StepId> step_id;
    std::optional<core::OperationId> operation_id;
    SessionEventKind kind = SessionEventKind::SystemNotice;
    core::Value content;
    std::vector<core::ArtifactId> evidence_artifacts;
    std::optional<core::EventId> supersedes_event_id;
    core::SystemTimePoint occurred_at{};
    bool redacted = false;
};

struct SessionQuery {
    core::SessionId session_id;
    SessionEventSequence after_sequence;  // Exclusive cursor, zero starts at the beginning.
    std::optional<core::TaskId> task_id;
    std::size_t limit = 64;  // Maximum matching records. Zero returns an empty page.
    bool include_redacted = false;
};

}  // namespace concrete::session
