#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace concrete::runtime {

class IExecutor {
public:
    virtual ~IExecutor() = default;
    // Queue work for a later turn. Never invoke it inline or wait for its completion.
    virtual bool post(std::function<void()> work) noexcept = 0;
    // A call from within work requests closure. An outside owner completes the drain.
    virtual void shutdown() noexcept = 0;
};

// Work items must return normally. A worker may request shutdown; its owner
// completes the join from outside the pool before destroying the executor.
class ThreadPoolExecutor final : public IExecutor {
public:
    explicit ThreadPoolExecutor(std::size_t worker_count = 1);
    ~ThreadPoolExecutor() override;
    bool post(std::function<void()> work) noexcept override;
    void shutdown() noexcept override;

private:
    void run();
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::function<void()>> work_;
    bool closed_ = false;
    std::vector<std::thread> workers_;
    std::once_flag joined_;
};

class ManualExecutor final : public IExecutor {
public:
    ~ManualExecutor() override;
    bool post(std::function<void()> work) noexcept override;
    void shutdown() noexcept override;
    bool run_one();
    std::size_t run_all();
    std::size_t pending_count() const;

private:
    mutable std::mutex mutex_;
    std::condition_variable idle_;
    std::thread::id owner_;
    std::deque<std::function<void()>> work_;
    bool closed_ = false;
};

}  // namespace concrete::runtime
