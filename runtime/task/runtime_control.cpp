#include <concrete/runtime/task/runtime_control.hpp>

namespace concrete::runtime {
using namespace concrete::core;

AdvanceCheckResult RuntimeControl::allow_advance(const Task& task, const CancelToken& task_cancel,
                                                 SteadyTimePoint now) const {
    if (is_terminal(task.state)) {
        return {false, Error{ErrorCode::IllegalStateTransition, "Task is terminal"}, task.cancel_reason};
    }
    if (const auto reason = task_cancel.reason()) {
        return {false, Error{ErrorCode::Cancelled, "Task cancellation requested"}, reason};
    }
    if (task.deadline.is_expired(now)) {
        return {false, Error{ErrorCode::Timeout, "Task deadline reached"}, CancelReason::TimedOut};
    }
    if (assess_budget(task.budget, task.usage).exceeded) {
        return {false, Error{ErrorCode::BudgetExhausted, "Task usage exceeds its budget"},
                CancelReason::BudgetExhausted};
    }
    if (policy_.max_repeated_identical_actions && repeated_actions_ >= policy_.max_repeated_identical_actions) {
        return {false, Error{ErrorCode::BudgetExhausted, "Repeated identical actions without progress"},
                CancelReason::BudgetExhausted};
    }
    if (policy_.max_consecutive_rejections && consecutive_rejections_ >= policy_.max_consecutive_rejections) {
        return {false, Error{ErrorCode::BudgetExhausted, "Consecutive decision rejections without progress"},
                CancelReason::BudgetExhausted};
    }
    return {true, {}, {}};
}

void RuntimeControl::record_action_fingerprint(std::string_view fingerprint) {
    if (fingerprint != last_fingerprint_) {
        last_fingerprint_ = fingerprint;
        repeated_actions_ = 0;
    }
    // Only the distance to the configured threshold matters.
    if (repeated_actions_ < policy_.max_repeated_identical_actions) ++repeated_actions_;
}

void RuntimeControl::record_rejection() {
    if (consecutive_rejections_ < policy_.max_consecutive_rejections) ++consecutive_rejections_;
}

void RuntimeControl::record_progress() {
    last_fingerprint_.clear();
    repeated_actions_ = 0;
    reset_rejections();
}

}  // namespace concrete::runtime
