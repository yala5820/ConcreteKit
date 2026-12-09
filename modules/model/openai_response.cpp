#include "openai_wire.hpp"
#include "json.hpp"

#include <limits>

namespace concrete::modules::model::detail {
namespace {
using core::Value;
const Value& field(const Value& value, const char* name) {
    static const Value absent;
    if (const auto* object = value.get_if<Value::Object>()) {
        auto it = object->find(name);
        if (it != object->end()) return it->second;
    }
    return absent;
}

std::optional<std::uint64_t> count(const Value& value) {
    auto n = value.get_if<std::int64_t>();
    if (!n || *n < 0) return {};
    return static_cast<std::uint64_t>(*n);
}

std::optional<core::Duration> milliseconds(const Value& value) {
    double n;
    if (auto d = value.get_if<double>()) n = *d;
    else if (auto i = value.get_if<std::int64_t>()) n = static_cast<double>(*i);
    else return {};
    using Millis = std::chrono::duration<double, std::milli>;
    if (n < 0 || n >= Millis(core::Duration::max()).count()) return {};
    return std::chrono::duration_cast<core::Duration>(Millis(n));
}

void metrics(const Value& root, cm::InferenceMetrics& result) {
    const auto& usage = field(root, "usage");
    const auto& timings = field(root, "timings");
    if (auto n = count(field(usage, "prompt_tokens"))) result.prompt_tokens = n;
    if (auto n = count(field(usage, "completion_tokens"))) result.generated_tokens = n;
    auto cached = count(field(field(usage, "prompt_tokens_details"), "cached_tokens"));
    if (!cached) cached = count(field(timings, "cache_n"));
    if (!cached) cached = count(field(root, "cache_n"));
    if (!result.generated_tokens) result.generated_tokens = count(field(timings, "predicted_n"));
    // llama-server reports newly evaluated prompt tokens separately from cached tokens.
    if (!result.prompt_tokens && cached) {
        auto fresh = count(field(timings, "prompt_n"));
        if (fresh && *fresh <= std::numeric_limits<std::uint64_t>::max() - *cached)
            result.prompt_tokens = *fresh + *cached;
    }
    if (cached) {
        result.reused_prompt_tokens = cached;
        result.cache_metrics_source = cm::MetricSource::BackendReported;
    }
    if (auto time = milliseconds(field(timings, "prompt_ms"))) result.prefill_time = time;
    if (auto time = milliseconds(field(timings, "predicted_ms"))) result.decode_time = time;
    if (result.prefill_time || result.decode_time) result.timing_source = cm::MetricSource::BackendReported;
}

cm::FinishReason reason(const std::string& text) {
    if (text == "stop") return cm::FinishReason::Stop;
    if (text == "tool_calls") return cm::FinishReason::ToolCalls;
    if (text == "length") return cm::FinishReason::Length;
    if (text == "content_filter") return cm::FinishReason::ContentFiltered;
    return cm::FinishReason::Error;
}

bool fragment(const Value& value, std::string& target) {
    if (auto s = value.get_if<std::string>()) { target = *s; return true; }
    return value.type() == Value::Type::Null;
}

bool read_message(const Value& message, bool stream, Exchange& exchange) {
    if (!message.get_if<Value::Object>()) return false;
    const auto& content = field(message, "content");
    if (const auto* text = content.get_if<std::string>()) {
        if (!text->empty() && !exchange.emit(cm::TextDelta{*text})) return false;
    } else if (content.type() != Value::Type::Null) return false;
    const auto& calls = field(message, "tool_calls");
    if (calls.type() == Value::Type::Null) return true;
    const auto* array = calls.get_if<Value::Array>();
    if (!array) return false;
    std::uint64_t position = 0;
    for (const auto& item : *array) {
        cm::ToolCallDelta delta;
        auto index = stream ? count(field(item, "index")) : std::optional<std::uint64_t>(position++);
        if (!index || !item.get_if<Value::Object>()) return false;
        const auto& type = field(item, "type");
        if (type.type() != Value::Type::Null && type != Value("function")) return false;
        delta.call_index = *index;
        const auto& fn = field(item, "function");
        if (fn.type() != Value::Type::Null && !fn.get_if<Value::Object>()) return false;
        if (!fragment(field(item, "id"), delta.call_id_fragment) ||
            !fragment(field(fn, "name"), delta.tool_id_fragment) ||
            !fragment(field(fn, "arguments"), delta.arguments_fragment) || !exchange.emit(delta)) return false;
    }
    return true;
}
}  // namespace

bool read_completion(std::string_view json, bool stream, Exchange& exchange) {
    auto parsed = parse_json(json);
    if (!parsed.ok()) return false;
    const auto& root = parsed.value();
    metrics(root, exchange.response.metrics);
    if (field(root, "error").type() != Value::Type::Null) return false;
    if (auto model_id = field(root, "model").get_if<std::string>()) exchange.response.model_id = *model_id;
    const auto* choices = field(root, "choices").get_if<Value::Array>();
    if (!choices) return false;
    if (choices->empty()) return stream && field(root, "usage").get_if<Value::Object>();
    // Requests ask for exactly one choice. Never combine calls from different alternatives.
    if (choices->size() != 1 || exchange.response.finish_reason != cm::FinishReason::Unknown) return false;
    const auto& choice = choices->front();
    const auto& index = field(choice, "index");
    if (index.type() != Value::Type::Null && count(index) != 0u) return false;
    if (!read_message(field(choice, stream ? "delta" : "message"), stream, exchange)) return false;
    const auto& finish = field(choice, "finish_reason");
    if (auto name = finish.get_if<std::string>()) exchange.response.finish_reason = reason(*name);
    else if (!stream || finish.type() != Value::Type::Null) return false;
    return true;
}

bool SseDecoder::dispatch() {
    if (data_.empty()) return true;
    data_.pop_back();  // Final SSE data-line separator.
    bool valid = !done_;
    if (data_ == "[DONE]") done_ = true;
    else valid = valid && read_completion(data_, true, exchange_);
    data_.clear();
    return valid;
}

bool SseDecoder::end_line() {
    if (!line_.empty() && line_.back() == '\r') line_.pop_back();
    if (line_.empty()) return dispatch();
    if (line_.compare(0, 5, "data:") == 0) {
        std::size_t start = line_.size() > 5 && line_[5] == ' ' ? 6 : 5;
        data_.append(line_, start, std::string::npos);
        data_.push_back('\n');
    }
    line_.clear();
    return true;
}

bool SseDecoder::on_chunk(std::string_view bytes) {
    if (!exchange_.running()) return false;
    for (char c : bytes) {
        if (c != '\n') line_.push_back(c);
        else if (!end_line()) {
            exchange_.response.error = core::Error{core::ErrorCode::BackendError, "Invalid SSE completion"};
            return false;
        }
    }
    return exchange_.running();
}

bool SseDecoder::complete() {
    return end_line() && dispatch() && done_;
}
}  // namespace concrete::modules::model::detail
