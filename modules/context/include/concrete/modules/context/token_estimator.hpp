#pragma once

#include <concrete/contracts/model/types.hpp>

#include <cstdint>

namespace concrete::modules::context {

class ITokenEstimator {
public:
    virtual ~ITokenEstimator() = default;
    virtual std::uint64_t estimate_message(const model::Message&) const noexcept = 0;
    virtual std::uint64_t estimate_tools(const model::ModelToolSet&) const noexcept = 0;
};

// Counts UTF-8 bytes, rounding up per message or tool. A zero divisor uses one byte per token.
class CharBudgetTokenEstimator final : public ITokenEstimator {
public:
    explicit CharBudgetTokenEstimator(std::uint64_t chars_per_token = 4, std::uint64_t per_message_overhead = 4,
                                      std::uint64_t artifact_placeholder_tokens = 32, std::uint64_t per_tool_overhead = 8);
    std::uint64_t estimate_message(const model::Message& message) const noexcept override;
    std::uint64_t estimate_tools(const model::ModelToolSet& tools) const noexcept override;

private:
    std::uint64_t chars_per_token_;
    std::uint64_t per_message_overhead_;
    std::uint64_t artifact_placeholder_tokens_;
    std::uint64_t per_tool_overhead_;
};

}  // namespace concrete::modules::context
