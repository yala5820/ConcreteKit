#include "openai_wire.hpp"
#include "json.hpp"

#include <algorithm>

namespace concrete::modules::model::detail {
namespace {
using core::Value;
using Object = Value::Object;
using Array = Value::Array;
using core::ErrorCode;

const char* role(cm::MessageRole value) {
    switch (value) {
    case cm::MessageRole::System: return "system";
    case cm::MessageRole::User: return "user";
    case cm::MessageRole::Assistant: return "assistant";
    case cm::MessageRole::Tool: return "tool";
    }
    return "";
}

core::Result<Value> message(const cm::Message& input) {
    using Result = core::Result<Value>;
    std::string text;
    for (const auto& part : input.content) {
        const auto* content = std::get_if<cm::TextPart>(&part);
        if (!content) return Result::failure({ErrorCode::InvalidArgument, "HTTP inference requires resolved text content"});
        text += content->text;
    }
    Object result{{"role", role(input.role)}, {"content", std::move(text)}};
    if (input.tool_call_id) result.emplace("tool_call_id", *input.tool_call_id);
    if (!input.tool_calls.empty()) {
        Array calls;
        for (const auto& call : input.tool_calls) {
            auto args = encode_json(call.arguments);
            if (!args.ok()) return Result::failure(args.error());
            calls.emplace_back(Object{{"id", call.call_id}, {"type", "function"},
                {"function", Object{{"name", call.tool_id}, {"arguments", std::move(args).value()}}}});
        }
        result.emplace("tool_calls", std::move(calls));
    }
    return Result::success(std::move(result));
}

void cache_headers(const OpenAiHttpProviderConfig& config, const cm::ModelRequest& request,
                   std::vector<HttpHeader>& headers) {
    if (!config.emit_cache_hint_headers || !request.cache_hint || !cm::is_supported(config.capabilities.cache.prefix_reuse))
        return;
    const auto& scope = request.cache_hint->scope;
    // Only a trusted product-public namespace may leave the host. Private task
    // identifiers, session affinity and compatibility tags never enter headers.
    if (scope.kind != cm::CacheScopeKind::ProductPublicReadOnly) return;
    const auto& id = scope.namespace_id.value;
    if (id.empty() || id.size() > 128 || !std::all_of(id.begin(), id.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '-' || c == '_' || c == '.';
    })) return;
    headers.push_back({"X-Concrete-Cache-Scope", "product-public-read-only"});
    headers.push_back({"X-Concrete-Cache-Namespace", id});
}
}  // namespace

core::Result<HttpRequest> http_request(const OpenAiHttpProviderConfig& config, const cm::ModelRequest& request,
                                      bool stream, const core::CancelToken& token) {
    using Result = core::Result<HttpRequest>;
    Object body{{"model", config.model_name}, {"stream", stream}};
    Array messages;
    for (const auto& input : request.messages) {
        auto encoded = message(input);
        if (!encoded.ok()) return Result::failure(encoded.error());
        messages.push_back(std::move(encoded).value());
    }
    body.emplace("messages", std::move(messages));
    if (request.tools && !request.tools->tools.empty()) {
        Array tools;
        for (const auto& spec : request.tools->tools)
            tools.emplace_back(Object{{"type", "function"}, {"function", Object{{"name", spec.tool_id},
                {"description", spec.description}, {"parameters", spec.input_schema}}}});
        body.emplace("tools", std::move(tools));
    }
    const auto& constraint = request.output_constraint;
    if (cm::is_supported(constraint.mode_support(config.capabilities.structured_output))) {
        switch (constraint.mode) {
        case cm::OutputConstraintMode::FreeText: break;
        case cm::OutputConstraintMode::JsonObject:
            body.emplace("response_format", Object{{"type", "json_object"}});
            break;
        case cm::OutputConstraintMode::JsonSchema:
            if (!constraint.schema.get_if<Object>())
                return Result::failure({ErrorCode::InvalidArgument, "Expected JSON schema object"});
            body.emplace("response_format", Object{{"type", "json_schema"}, {"json_schema",
                Object{{"name", "response"}, {"schema", constraint.schema}, {"strict", constraint.required}}}});
            break;
        case cm::OutputConstraintMode::SamplingGrammar:
            if (constraint.grammar.empty()) return Result::failure({ErrorCode::InvalidArgument, "Empty sampling grammar"});
            body.emplace("grammar", constraint.grammar);
            break;
        }
    }
    if (stream) body.emplace("stream_options", Object{{"include_usage", true}});
    const auto& sampling = request.sampling;
    if (sampling.temperature) body.emplace("temperature", *sampling.temperature);
    if (sampling.top_p) body.emplace("top_p", *sampling.top_p);
    if (sampling.stop_sequences) body.emplace("stop", Array(sampling.stop_sequences->begin(), sampling.stop_sequences->end()));
    auto json = encode_json(std::move(body));
    if (!json.ok()) return Result::failure(json.error());
    // Value integers are signed. Preserve all 64 bits of unsigned wire fields.
    auto wire = std::move(json).value();
    wire.pop_back();
    if (sampling.seed) wire += ",\"seed\":" + std::to_string(*sampling.seed);
    if (sampling.max_output_tokens) wire += ",\"max_tokens\":" + std::to_string(*sampling.max_output_tokens);
    if (sampling.top_k) wire += ",\"top_k\":" + std::to_string(*sampling.top_k);
    wire += '}';
    HttpRequest http{"POST", config.endpoint_url, config.extra_headers, std::move(wire),
                     request.deadline, token, request.request_id.value};
    http.headers.push_back({"Content-Type", "application/json"});
    if (!config.api_key.empty()) http.headers.push_back({"Authorization", "Bearer " + config.api_key});
    cache_headers(config, request, http.headers);
    return Result::success(std::move(http));
}
}  // namespace concrete::modules::model::detail
