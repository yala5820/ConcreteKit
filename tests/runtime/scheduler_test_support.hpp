#pragma once

#include <concrete/runtime/scheduler/task_scheduler.hpp>

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

namespace scheduler_test {
using namespace concrete::core;
using namespace concrete::runtime;
using namespace std::chrono_literals;

inline SchedulerOptions manual_time() {
    return {[] { return SteadyTimePoint{}; }, false};
}
inline TaskCreateParams params(std::string id, TaskPriority priority = TaskPriority::Normal) {
    TaskCreateParams p;
    p.task_id = TaskId{std::move(id)};
    p.session_id = SessionId{"session"};
    p.priority = priority;
    p.created_at = {};
    return p;
}
inline Event event(TaskId id, EventKind kind = EventKind::ExternalSignal) {
    Event e;
    e.kind = kind;
    e.task_id = std::move(id);
    return e;
}
struct Driver final : ITaskDriver {
    std::function<void(TaskMachine&, const Event&, SteadyTimePoint)> handle;
    void on_task_event(TaskMachine& task, const Event& e, SteadyTimePoint now) override {
        if (handle) handle(task, e, now);
    }
};
class Latch {
public:
    void signal() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = true;
        cv_.notify_all();
    }
    bool wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, 5s, [&] { return open_; });
    }
private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool open_ = false;
};
}  // namespace scheduler_test
