#include "history.hpp"
#include "canonical.hpp"

#include <algorithm>
#include <iterator>
#include <map>
#include <string_view>

namespace concrete::modules::context::detail {
namespace {
using core::Value;
using model::CapabilitySupport;
using model::Message;
using model::MessageRole;
using session::SessionEvent;
using Kind = session::SessionEventKind;

const Value* field(const Value& value, const char* key) {
    const auto* object = value.get_if<Value::Object>();
    if (!object) return nullptr;
    const auto it = object->find(key);
    return it == object->end() ? nullptr : &it->second;
}

const std::string* string_field(const Value& value, const char* key) {
    const auto* item = field(value, key);
    return item ? item->get_if<std::string>() : nullptr;
}

const std::string* call_id(const Value& content) {
    for (auto key : {"tool_call_id", "call_id", "model_call_id"}) {
        if (const auto* id = string_field(content, key); id && !id->empty()) return id;
    }
    return nullptr;
}

bool media_category(std::string_view type, std::string_view prefix) {
    if (type.size() < prefix.size()) return false;
    return std::equal(prefix.begin(), prefix.end(), type.begin(), [](char lower, char c) {
        return lower == (c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
    });
}

// Session evidence contains opaque IDs. Only an explicitly typed content part can
// be projected as media. Untyped evidence stays a reference in the transcript.
bool append_media(Message& message, const Value& part, const model::InferenceCapabilities& caps) {
    const auto* id = string_field(part, "artifact_id");
    const auto* type = string_field(part, "media_type");
    if (!id || id->empty() || !type || type->empty()) return false;
    const bool supported_image = media_category(*type, "image/") && model::is_supported(caps.vision_input);
    const bool supported_audio = media_category(*type, "audio/") && model::is_supported(caps.audio_input);
    if (!supported_image && !supported_audio) {
        message.content.emplace_back(model::TextPart{"Artifact reference: " + canonical(part)});
    } else {
        model::ArtifactPart artifact{core::ArtifactId{*id}, *type, {}};
        if (const auto* description = string_field(part, "description")) artifact.description = utf8_text(*description);
        message.content.emplace_back(std::move(artifact));
    }
    return true;
}

void append_content(Message& message, const Value& content, const model::InferenceCapabilities& caps) {
    if (append_media(message, content, caps)) return;
    if (const auto* parts = content.get_if<Value::Array>()) {
        // Ordinary arrays are data. Treat the array as a part list only if it contains typed media.
        if (std::any_of(parts->begin(), parts->end(), [](const Value& part) {
            return string_field(part, "artifact_id") && string_field(part, "media_type");
        })) {
            for (const auto& part : *parts) append_content(message, part, caps);
            return;
        }
    }
    const auto* text = content.get_if<std::string>();
    message.content.emplace_back(model::TextPart{text ? utf8_text(*text) : canonical(content)});
}

Message project(const SessionEvent& event, const model::InferenceCapabilities& caps) {
    Message message;
    const auto notice = [&](std::string label) {
        message.content.emplace_back(model::TextPart{std::move(label)});
    };
    switch (event.kind) {
    case Kind::UserMessage: break;
    case Kind::AssistantMessage: message.role = MessageRole::Assistant; break;
    case Kind::ToolProposal: {
        message.role = MessageRole::Assistant;
        const auto* id = call_id(event.content);
        const auto* tool = string_field(event.content, "tool_id");
        const auto* args = field(event.content, "arguments");
        if (caps.structured_output.native_tool_calling != CapabilitySupport::Unsupported &&
            id && tool && !tool->empty() && args && args->get_if<Value::Object>()) {
            const auto* raw = string_field(event.content, "raw_arguments");
            message.tool_calls.push_back({*id, *tool, *args, raw ? *raw : canonical(*args)});
        } else {
            notice("Tool proposal");
        }
        break;
    }
    case Kind::ToolReceipt: notice("Tool receipt"); break;
    case Kind::ObservationNote: notice("Observation"); break;
    case Kind::SummaryAnchor: notice("Session summary"); break;
    case Kind::Correction:
        notice("Correction superseding " + (event.supersedes_event_id ? canonical(event.supersedes_event_id->value) : "null"));
        break;
    case Kind::ErrorRecord: notice("Error record"); break;
    case Kind::SystemNotice: message.role = MessageRole::System; notice("System notice"); break;
    }
    if (message.tool_calls.empty()) append_content(message, event.content, caps);
    for (const auto& id : event.evidence_artifacts) {
        if (!id.value.empty()) notice("Evidence artifact: " + canonical(id.value));
    }
    return message;
}

bool valid_anchor(const SessionEvent& event) {
    if (event.kind != Kind::SummaryAnchor) return false;
    const auto* text = event.content.get_if<std::string>();
    return !event.evidence_artifacts.empty() ||
           (event.content.type() != Value::Type::Null && (!text || !text->empty()));
}

struct HistoryMessage {
    Message message;
    std::uint64_t tokens;
    std::optional<std::size_t> receipt;
};

// A custom estimator can return UINT64_MAX for a single message. Retain the
// carry when summing so removing an old event restores the exact remaining cost.
struct HistoryCost {
    std::uint64_t tokens = 0;
    std::size_t carries = 0;
    void add(std::uint64_t cost) {
        tokens += cost;
        if (tokens < cost) ++carries;
    }
    void remove(std::uint64_t cost) {
        if (tokens < cost) --carries;
        tokens -= cost;
    }
};
}  // namespace

void append_history(const concrete::context::ContextBuildRequest& request, const ITokenEstimator& estimator,
                    std::uint64_t& remaining, concrete::context::ContextBuildResult& result) {
    std::vector<const SessionEvent*> events;
    for (const auto& event : request.session_events) {
        if (!event.redacted && event.session_id == request.task.task().session_id) events.push_back(&event);
    }
    std::stable_sort(events.begin(), events.end(), [](const auto* a, const auto* b) {
        return a->sequence_no < b->sequence_no;
    });
    const auto anchor = std::find_if(events.rbegin(), events.rend(), [](const auto* e) { return valid_anchor(*e); });
    const auto first = anchor == events.rend() ? events.begin() : std::prev(anchor.base());

    std::map<std::string, std::size_t> pending_calls;
    std::vector<HistoryMessage> history;
    HistoryCost cost;
    for (auto it = first; it != events.end(); ++it) {
        const auto& event = **it;
        auto message = project(event, request.capabilities);
        if (!message.tool_calls.empty()) {
            pending_calls[message.tool_calls.front().call_id] = history.size();
        } else if (event.kind == Kind::ToolReceipt) {
            const auto* id = call_id(event.content);
            const auto proposal = id ? pending_calls.find(*id) : pending_calls.end();
            if (proposal != pending_calls.end()) {
                message.role = MessageRole::Tool;
                message.tool_call_id = *id;
                history[proposal->second].receipt = history.size();
                pending_calls.erase(proposal);
            }
        }
        const auto tokens = estimator.estimate_message(message);
        history.push_back({std::move(message), tokens, {}});
        cost.add(tokens);
    }

    std::size_t dropped = 0;
    while (cost.carries || cost.tokens > remaining) {
        auto& oldest = history[dropped++];
        cost.remove(oldest.tokens);
        if (oldest.receipt) {
            // A surviving orphan receipt remains readable as a notice. Reprice its new role.
            auto& reply = history[*oldest.receipt];
            cost.remove(reply.tokens);
            reply.message.role = MessageRole::User;
            reply.message.tool_call_id.reset();
            reply.tokens = estimator.estimate_message(reply.message);
            cost.add(reply.tokens);
        }
    }
    remaining -= cost.tokens;
    result.dropped_history_events = request.session_events.size() - (history.size() - dropped);
    for (; dropped < history.size(); ++dropped) result.messages.push_back(std::move(history[dropped].message));
}
}  // namespace concrete::modules::context::detail
