#pragma once

#include <concrete/contracts/core/task.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace concrete::runtime {

struct RuntimeControlPolicy {
    std::uint64_t max_repeated_identical_actions = 3;
    std::uint64_t max_consecutive_rejections = 3;
};

struct AdvanceCheckResult {
    bool allowed;
    std::optional<core::Error> stop_error;
    std::optional<core::CancelReason> cancel_reason;
};

class RuntimeControl {
public:
    explicit RuntimeControl(RuntimeControlPolicy policy = {}) : policy_(policy) {}
    AdvanceCheckResult allow_advance(const core::Task& task, const core::CancelToken& task_cancel,
                                     core::SteadyTimePoint now) const;
    void record_action_fingerprint(std::string_view fingerprint);
    void record_rejection();
    void reset_rejections() noexcept { consecutive_rejections_ = 0; }
    void record_progress();

private:
    RuntimeControlPolicy policy_;
    std::string last_fingerprint_;
    std::uint64_t repeated_actions_ = 0;
    std::uint64_t consecutive_rejections_ = 0;
};

}  // namespace concrete::runtime
