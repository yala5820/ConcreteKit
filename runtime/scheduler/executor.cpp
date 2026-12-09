#include <concrete/runtime/scheduler/executor.hpp>

#include <algorithm>
#include <utility>

namespace concrete::runtime {
namespace {
thread_local const ThreadPoolExecutor* current_pool = nullptr;
}

ThreadPoolExecutor::ThreadPoolExecutor(std::size_t worker_count) {
    worker_count = std::max<std::size_t>(1, worker_count);
    workers_.reserve(worker_count);
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try {
#endif
        for (std::size_t i = 0; i < worker_count; ++i) workers_.emplace_back([this] { run(); });
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    } catch (...) {
        shutdown();
        throw;
    }
#endif
}

ThreadPoolExecutor::~ThreadPoolExecutor() { shutdown(); }

bool ThreadPoolExecutor::post(std::function<void()> work) noexcept {
    if (!work) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) return false;
        work_.push_back(std::move(work));
    }
    changed_.notify_one();
    return true;
}

void ThreadPoolExecutor::run() {
    current_pool = this;
    for (;;) {
        std::function<void()> work;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [&] { return closed_ || !work_.empty(); });
            if (work_.empty()) return;
            work = std::move(work_.front());
            work_.pop_front();
        }
        work();
    }
}

void ThreadPoolExecutor::shutdown() noexcept {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        closed_ = true;
    }
    changed_.notify_all();
    if (current_pool == this) return;
    std::call_once(joined_, [&] { for (auto& worker : workers_) worker.join(); });
}

ManualExecutor::~ManualExecutor() { shutdown(); }

bool ManualExecutor::post(std::function<void()> work) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_ || !work) return false;
    work_.push_back(std::move(work));
    return true;
}

bool ManualExecutor::run_one() {
    std::function<void()> work;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (owner_ != std::thread::id{} || work_.empty()) return false;
        owner_ = std::this_thread::get_id();
        work = std::move(work_.front());
        work_.pop_front();
    }
    work();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        owner_ = {};
    }
    idle_.notify_all();
    return true;
}

std::size_t ManualExecutor::run_all() {
    std::size_t count = 0;
    while (run_one()) ++count;
    return count;
}

std::size_t ManualExecutor::pending_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return work_.size();
}

void ManualExecutor::shutdown() noexcept {
    std::unique_lock<std::mutex> lock(mutex_);
    closed_ = true;
    if (owner_ == std::this_thread::get_id()) return;
    for (;;) {
        idle_.wait(lock, [&] { return owner_ == std::thread::id{}; });
        if (work_.empty()) return;
        lock.unlock();
        run_all();
        lock.lock();
    }
}

}  // namespace concrete::runtime
