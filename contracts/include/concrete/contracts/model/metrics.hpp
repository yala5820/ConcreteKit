#pragma once

#include <concrete/contracts/core/time.hpp>

#include <cstdint>
#include <optional>

namespace concrete::model {

enum class MetricSource { Unknown, HostMeasured, BackendReported, Mixed };

struct InferenceMetrics {
    std::optional<std::uint64_t> prompt_tokens;
    std::optional<std::uint64_t> generated_tokens;
    std::optional<std::uint64_t> reused_prompt_tokens;

    // Backend-instance pool snapshots. Never sum them across requests.
    std::optional<std::uint64_t> kv_pool_allocated_bytes;
    std::optional<std::uint64_t> kv_active_bytes;
    std::optional<std::uint64_t> kv_reclaimable_bytes;

    std::optional<core::Duration> queue_time;
    std::optional<core::Duration> prefill_time;
    std::optional<core::Duration> time_to_first_token;
    std::optional<core::Duration> decode_time;
    std::optional<core::Duration> total_time;
    MetricSource timing_source = MetricSource::Unknown;
    MetricSource cache_metrics_source = MetricSource::Unknown;

    constexpr std::optional<double> prompt_reuse_ratio() const noexcept {
        if (!prompt_tokens || !reused_prompt_tokens || *prompt_tokens == 0 ||
            *reused_prompt_tokens > *prompt_tokens) {
            return std::nullopt;
        }
        return static_cast<double>(*reused_prompt_tokens) / static_cast<double>(*prompt_tokens);
    }
};

}  // namespace concrete::model
