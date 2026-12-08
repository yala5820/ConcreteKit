#pragma once

#include <concrete/contracts/model/types.hpp>

#include <cstdint>
#include <string>
#include <utility>
#include <variant>

namespace concrete::model {

struct TextDelta {
    std::string text;
};

// Buffer fragments per request and call_index. Only a fully parsed, validated
// ModelToolCall from the final response can be considered for execution.
struct ToolCallDelta {
    std::uint64_t call_index = 0;
    std::string call_id_fragment;
    std::string tool_id_fragment;
    std::string arguments_fragment;
};

struct StreamCompleted {
    ModelResponse response;
};

struct StreamFailed {
    core::Error error;
    InferenceMetrics metrics;
    bool backend_stopped_confirmed = false;
};

struct StreamCancelled {
    explicit StreamCancelled(core::CancelReason why, InferenceMetrics usage = {}, bool stopped = false)
        : reason(why), metrics(std::move(usage)), backend_stopped_confirmed(stopped) {}
    core::CancelReason reason;
    InferenceMetrics metrics;
    bool backend_stopped_confirmed;
};

struct StreamEvent {
    using Payload = std::variant<TextDelta, ToolCallDelta, StreamCompleted, StreamFailed, StreamCancelled>;
    ModelRequestId request_id;
    std::uint64_t sequence_no = 0;  // Starts at zero and increases within one request.
    Payload payload;
};

}  // namespace concrete::model
