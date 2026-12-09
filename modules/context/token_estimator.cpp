#include <concrete/modules/context/token_estimator.hpp>
#include "canonical.hpp"

#include <algorithm>
#include <limits>

namespace concrete::modules::context {
namespace {
void add(std::uint64_t& total, std::uint64_t cost) {
    total += std::min(cost, std::numeric_limits<std::uint64_t>::max() - total);
}

std::uint64_t tokens(std::uint64_t bytes, std::uint64_t divisor) {
    return bytes / divisor + (bytes % divisor != 0);
}
}  // namespace

CharBudgetTokenEstimator::CharBudgetTokenEstimator(std::uint64_t chars_per_token, std::uint64_t per_message_overhead,
    std::uint64_t artifact_placeholder_tokens, std::uint64_t per_tool_overhead)
    : chars_per_token_(std::max<std::uint64_t>(1, chars_per_token)), per_message_overhead_(per_message_overhead),
      artifact_placeholder_tokens_(artifact_placeholder_tokens), per_tool_overhead_(per_tool_overhead) {}

std::uint64_t CharBudgetTokenEstimator::estimate_message(const model::Message& message) const noexcept {
    std::uint64_t cost = per_message_overhead_;
    std::uint64_t bytes = message.tool_call_id ? message.tool_call_id->size() : 0;
    for (const auto& part : message.content) {
        if (const auto* text = std::get_if<model::TextPart>(&part)) {
            add(bytes, text->text.size());
        } else {
            const auto& artifact = std::get<model::ArtifactPart>(part);
            add(cost, artifact_placeholder_tokens_);
            add(bytes, artifact.artifact_id.value.size());
            add(bytes, artifact.media_type.size());
            if (artifact.description) add(bytes, artifact.description->size());
        }
    }
    for (const auto& call : message.tool_calls) {
        add(bytes, call.call_id.size());
        add(bytes, call.tool_id.size());
        add(bytes, detail::canonical(call.arguments).size());
        add(bytes, call.raw_arguments.size());
    }
    add(cost, tokens(bytes, chars_per_token_));
    return cost;
}

std::uint64_t CharBudgetTokenEstimator::estimate_tools(const model::ModelToolSet& tools) const noexcept {
    std::uint64_t total = 0;
    for (const auto& spec : tools.tools) {
        std::uint64_t bytes = spec.tool_id.size();
        add(bytes, spec.tool_version.size());
        add(bytes, spec.description.size());
        add(bytes, detail::canonical(spec.input_schema).size());
        add(total, per_tool_overhead_);
        add(total, tokens(bytes, chars_per_token_));
    }
    return total;
}
}  // namespace concrete::modules::context
