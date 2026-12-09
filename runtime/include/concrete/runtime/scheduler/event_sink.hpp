#pragma once

#include <concrete/contracts/core/event.hpp>
#include <concrete/runtime/task/task_machine.hpp>

namespace concrete::runtime {

class IEventSink {
public:
    virtual ~IEventSink() = default;
    // Thread-safe enqueue. Posting never runs task logic on the caller's stack.
    virtual bool post_event(core::Event event) noexcept = 0;
};

class ITaskDriver {
public:
    virtual ~ITaskDriver() = default;
    // The scheduler applies each event once and invokes the driver for runnable
    // steps. Each task has one owner; callbacks run without scheduler locks.
    // Post follow-up events via IEventSink. Never wait for I/O or child tasks,
    // retain the machine reference beyond the call, or throw from a callback.
    virtual void on_task_event(TaskMachine& task, const core::Event& event, core::SteadyTimePoint now) = 0;

    // Opt in to a cleanup turn when applying an event makes the task terminal.
    // The scheduler continues to audit late receipts on the task's strand.
    virtual bool wants_terminal_event() const noexcept { return false; }

    // The token preserves the initiating reason if cancellation races a runnable turn.
    virtual void on_scheduled_event(TaskMachine& task, const core::Event& event,
                                    core::SteadyTimePoint now, const core::CancelToken&) {
        on_task_event(task, event, now);
    }
};

}  // namespace concrete::runtime
