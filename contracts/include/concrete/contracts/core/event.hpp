#pragma once

#include <concrete/contracts/core/observation.hpp>

#include <optional>
#include <variant>

namespace concrete::core {

enum class EventKind {
    TaskSubmitted, GoalUpdated, CancelRequested, SuspendRequested, ResumeRequested,
    OperationAccepted, OperationProgress, OperationCompleted, UserConfirmation,
    UserInput, SubtaskCompleted, ExternalSignal, TimerFired
};

enum class EventSource { Application, User, Runtime, Backend, Subtask, External, Timer };

struct Event {
    EventId event_id;
    std::optional<TaskId> task_id;
    std::optional<SessionId> session_id;
    std::optional<OperationId> operation_id;
    SystemTimePoint occurred_at{};
    EventKind kind = EventKind::ExternalSignal;
    EventSource source = EventSource::External;
    std::variant<Value, Observation> payload;
};

enum class OutputDirectiveKind {
    TextDelta, FinalResponse, StatusUpdate, ProgressUpdate, ConfirmationPrompt, UserQuestion, TaskFinished
};

struct OutputDirective {
    OutputDirectiveKind kind = OutputDirectiveKind::StatusUpdate;
    TaskId task_id;
    SessionId session_id;
    std::optional<OperationId> operation_id;
    Value payload;
};

}  // namespace concrete::core
