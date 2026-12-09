#pragma once

#include "minimal_agent.hpp"

#include <charconv>

namespace minimal {

// Replay advances only when the preceding call has a matching rendered tool
// message. Read the number from the transcript, just as a model would.
inline std::optional<int> observed_counter(const model::ModelRequest& input, const std::string& call_id) {
    constexpr std::string_view label = "Succeeded: ";
    for (const auto& message : input.messages) {
        if (message.role != model::MessageRole::Tool || message.tool_call_id != call_id) continue;
        for (const auto& part : message.content) {
            const auto* text = std::get_if<model::TextPart>(&part);
            if (!text) continue;
            auto pos = text->text.find(label);
            if (pos == std::string::npos) continue;
            auto begin = text->text.data() + pos + label.size();
            int value = 0;
            if (std::from_chars(begin, text->text.data() + text->text.size(), value).ec == std::errc{}) return value;
        }
    }
    return {};
}

inline MinimalAgent::Replay counter_replay(bool increment) {
    return [increment](const model::ModelRequest& input) {
        modules::model::ReplayTurn turn;
        turn.backend_stopped_confirmed = true;
        auto before = observed_counter(input, "reading");
        auto after = observed_counter(input, "increment");
        if (!before || (increment && !after)) {
            turn.finish_reason = model::FinishReason::ToolCalls;
            turn.deltas.emplace_back(model::ToolCallDelta{0, before ? "increment" : "reading",
                                                        before ? "increment_counter" : "read_counter", "{}"});
        } else {
            auto report = "Counter read " + std::to_string(*before);
            if (after) report += " and incremented to " + std::to_string(*after);
            turn.deltas.emplace_back(model::TextDelta{report + "."});
        }
        return turn;
    };
}
}  // namespace minimal
