#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <utility>

namespace concrete::core {

enum class CancelReason : unsigned char {
    UserRequested = 1, SupersededByGoalUpdate, ParentCancelled, TimedOut,
    BudgetExhausted, SystemShutdown
};

class CancelToken {
public:
    CancelToken() = default;  // Unlinked, never cancelled.

    std::optional<CancelReason> reason() const noexcept {
        if (!state_) return std::nullopt;
        auto local = state_->reason.load(std::memory_order_acquire);
        if (local != active) return local;
        for (auto parent = state_->parent.get(); parent; parent = parent->parent.get()) {
            if (parent->reason.load(std::memory_order_acquire) != active) {
                // Latch the inherited reason, including when a local writer races us.
                if (record(CancelReason::ParentCancelled, local)) return CancelReason::ParentCancelled;
                return local;
            }
        }
        return std::nullopt;
    }

    bool is_cancelled() const noexcept { return reason().has_value(); }

private:
    friend class CancelSource;
    static constexpr CancelReason active{};
    static_assert(std::atomic<CancelReason>::is_always_lock_free, "Cancellation needs lock-free reads");
    struct State {
        explicit State(std::shared_ptr<State> link) : parent(std::move(link)) {}
        const std::shared_ptr<State> parent;
        std::atomic<CancelReason> reason{active};
    };

    explicit CancelToken(std::shared_ptr<State> state) : state_(std::move(state)) {}
    bool record(CancelReason why, CancelReason& expected) const noexcept {
        return state_->reason.compare_exchange_strong(expected, why, std::memory_order_acq_rel);
    }
    std::shared_ptr<State> state_;
};

class CancelSource {
public:
    CancelSource() : CancelSource(CancelToken{}) {}
    explicit CancelSource(const CancelToken& parent)
        : token_(std::make_shared<CancelToken::State>(parent.state_)) {}

    CancelToken token() const noexcept { return token_; }

    // Copies share cancellation authority. Only the first local request can win.
    bool cancel(CancelReason why = CancelReason::UserRequested) const noexcept {
        auto expected = CancelToken::active;
        return why != expected && token_.state_ && !token_.is_cancelled() && token_.record(why, expected);
    }

private:
    CancelToken token_;
};

}  // namespace concrete::core
