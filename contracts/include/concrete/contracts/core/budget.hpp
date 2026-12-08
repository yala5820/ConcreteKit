#pragma once

#include <concrete/contracts/core/time.hpp>

#include <cstdint>
#include <limits>
#include <optional>

namespace concrete::core {

// All limits are inclusive. nullopt is unbounded, zero is a finite limit.
struct TaskBudget {
    std::optional<std::uint64_t> steps;
    std::optional<std::uint64_t> inferences;
    std::optional<std::uint64_t> input_tokens;
    std::optional<std::uint64_t> output_tokens;
    std::optional<std::uint64_t> total_tokens;
    std::optional<std::uint64_t> retries;
    std::optional<std::uint64_t> delegation_depth;
    std::optional<std::uint64_t> subtasks;
    std::optional<Duration> total_time;
};

struct BudgetUsage {
    std::uint64_t steps = 0;
    std::uint64_t inferences = 0;
    std::uint64_t input_tokens = 0;
    std::uint64_t output_tokens = 0;
    std::uint64_t retries = 0;
    std::uint64_t delegation_depth = 0;  // Root is depth zero.
    std::uint64_t subtasks = 0;
    Duration elapsed{};

    // Derive the total from its two counters. nullopt means the sum overflowed.
    constexpr std::optional<std::uint64_t> total_tokens() const noexcept {
        if (input_tokens > std::numeric_limits<std::uint64_t>::max() - output_tokens) return std::nullopt;
        return input_tokens + output_tokens;
    }
};

struct BudgetAssessment {
    TaskBudget remaining;
    bool exceeded = false;
};

inline BudgetAssessment assess_budget(const TaskBudget& limits, const BudgetUsage& usage) noexcept {
    BudgetAssessment result{limits};
    auto consume = [&](auto& available, auto used) {
        if (!available) return;
        if (used > *available) {
            result.exceeded = true;
            *available = decltype(used){};
        } else {
            *available -= used;
        }
    };
    auto& left = result.remaining;
    consume(left.steps, usage.steps);
    consume(left.inferences, usage.inferences);
    consume(left.input_tokens, usage.input_tokens);
    consume(left.output_tokens, usage.output_tokens);
    // Deduct separately so input + output cannot wrap even at UINT64_MAX.
    consume(left.total_tokens, usage.input_tokens);
    consume(left.total_tokens, usage.output_tokens);
    consume(left.retries, usage.retries);
    consume(left.delegation_depth, usage.delegation_depth);
    consume(left.subtasks, usage.subtasks);
    consume(left.total_time, usage.elapsed > Duration::zero() ? usage.elapsed : Duration::zero());
    return result;
}

}  // namespace concrete::core
