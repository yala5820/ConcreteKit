#include <concrete/modules/context/default_context_builder.hpp>
#include "canonical.hpp"
#include "history.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <tuple>

namespace concrete::modules::context {
namespace {
using namespace concrete::context;
using detail::canonical;
using core::Value;
using model::CapabilitySupport;
using model::MessageRole;
using model::DeploymentLocation;
using Build = core::Result<ContextBuildResult>;

std::uint64_t input_ceiling(const ContextBuildRequest& request, std::uint64_t reserve) {
    auto limit = std::numeric_limits<std::uint64_t>::max();
    const auto& budget = request.task.remaining_budget();
    for (const auto cap : {request.max_input_tokens, budget.input_tokens, budget.total_tokens}) {
        if (cap) limit = std::min(limit, *cap);
    }
    const auto& caps = request.capabilities;
    if (caps.context_window_tokens) {
        const auto window = *caps.context_window_tokens;
        reserve = std::min(reserve, caps.max_output_tokens.value_or(reserve));
        limit = std::min(limit, window - std::min(window, reserve));
    }
    return limit;
}

std::string stable_prefix(const DefaultContextBuilderConfig& config, const ContextBuildRequest& request,
                          const model::ModelToolSet& tools) {
    std::string text = config.system_prompt;
    auto append = [&](const std::string& block) {
        if (block.empty()) return;
        if (!text.empty()) text += "\n\n";
        text += block;
    };
    for (const auto& block : config.static_knowledge_blocks) append(block);
    if (!tools.tools.empty() && config.render_tools_in_prompt_when_unsupported &&
        request.capabilities.structured_output.native_tool_calling == CapabilitySupport::Unsupported) {
        append("Tool catalog\n" + detail::tool_catalog(tools));
    }
    return text;
}

std::optional<model::CacheHint> project_cache(const ContextBuildRequest& request, std::size_t prefix_count) {
    using Scope = model::CacheScopeKind;
    const auto& caps = request.capabilities.cache;
    if (!request.cache_hint || caps.prefix_reuse == CapabilitySupport::Unsupported) return std::nullopt;
    auto hint = *request.cache_hint;
    const auto& scope = hint.scope;
    if (scope.kind != Scope::PrivateTask && scope.namespace_id.value.empty()) return std::nullopt;
    if (scope.kind == Scope::ProductPublicReadOnly &&
        (prefix_count == 0 || (scope.require_strict_isolation && caps.physical_prefix_sharing == CapabilitySupport::Unsupported))) {
        return std::nullopt;
    }
    if (caps.session_affinity == CapabilitySupport::Unsupported) hint.session_affinity.reset();
    if (caps.cache_retention_hints == CapabilitySupport::Unsupported) hint.retention = model::RetentionClass::Default;
    return hint;
}

std::string goal_text(const core::Task& task) {
    return "Current goal\n{\"completion_criteria\":" + canonical(task.goal.completion_criteria) +
           ",\"constraints\":" + canonical(task.goal.constraints) +
           ",\"goal_revision\":" + std::to_string(task.goal_revision.value()) +
           ",\"objective\":" + canonical(task.goal.objective) + "}";
}

std::string output_instruction(const model::OutputConstraint& output, const model::StructuredOutputCapabilities& caps) {
    if (model::is_supported(output.mode_support(caps))) return {};
    switch (output.mode) {
    case model::OutputConstraintMode::JsonObject: return "Return a JSON object.";
    case model::OutputConstraintMode::JsonSchema: return "Return JSON matching this schema\n" + canonical(output.schema);
    case model::OutputConstraintMode::SamplingGrammar: return "Follow this output grammar\n" + output.grammar;
    case model::OutputConstraintMode::FreeText: return {};
    }
    return {};
}

// Keep structured values whole. Only free text may be shortened, with an explicit
// marker and a fresh estimate for the complete candidate including its label.
class Suffix {
public:
    Suffix(const ITokenEstimator& estimator, std::uint64_t& remaining) : estimator_(estimator), remaining_(remaining) {}

    bool append(model::Message message) {
        auto cost = estimator_.estimate_message(message);
        if (cost > remaining_) return false;
        remaining_ -= cost;
        messages.push_back(std::move(message));
        return true;
    }

    void optional(const std::string& label, const std::string& body, bool free_text) {
        if (!complete || append(detail::text_message(MessageRole::User, label + body))) return;
        complete = false;
        if (!free_text || body.empty()) return;

        std::size_t low = 1, high = body.size() - 1;
        std::optional<model::Message> best;
        while (low <= high) {
            const auto mid = low + (high - low) / 2;
            auto end = mid;
            while (end && (static_cast<unsigned char>(body[end]) & 0xc0) == 0x80) --end;
            auto candidate = detail::text_message(MessageRole::User, label + body.substr(0, end) + " [truncated]");
            if (estimator_.estimate_message(candidate) <= remaining_) {
                if (end) best = std::move(candidate);
                low = mid + 1;
            } else {
                high = mid - 1;
            }
        }
        if (best) append(std::move(*best));
    }

    void value(const std::string& label, const Value& value) {
        if (const auto* text = value.get_if<std::string>()) optional(label, *text, true);
        else optional(label, canonical(value), false);
    }

    bool complete = true;
    std::vector<model::Message> messages;
private:
    const ITokenEstimator& estimator_;
    std::uint64_t& remaining_;
};

Value redact_keys(const Value& value, const std::set<std::string>& keys) {
    if (const auto* object = value.get_if<Value::Object>()) {
        Value::Object filtered;
        for (const auto& [key, item] : *object) {
            if (!keys.count(key)) filtered.emplace(key, redact_keys(item, keys));
        }
        return filtered;
    }
    if (const auto* array = value.get_if<Value::Array>()) {
        Value::Array filtered;
        for (const auto& item : *array) filtered.push_back(redact_keys(item, keys));
        return filtered;
    }
    return value;
}

void append_state(Suffix& suffix, const EnvironmentStateSnapshot& state, const std::set<std::string>& redacted) {
    std::set<std::string> stale(state.stale_keys.begin(), state.stale_keys.end());
    Value::Array names;
    for (const auto& key : stale) {
        if (!redacted.count(key)) names.emplace_back(key);
    }
    if (!names.empty()) suffix.optional("Stale keys requiring revalidation\n", canonical(std::move(names)), false);
    for (const auto& [key, value] : state.facts) {
        if (!suffix.complete) break;
        if (stale.count(key) || redacted.count(key)) continue;
        auto label = "Fresh fact " + canonical(key) + "\n";
        if (redacted.empty()) suffix.value(label, value);
        else suffix.value(label, redact_keys(value, redacted));
    }
}

const char* scope_name(MemoryScope scope) {
    switch (scope) {
    case MemoryScope::PrivateSession: return "PrivateSession";
    case MemoryScope::UserProfile: return "UserProfile";
    case MemoryScope::DomainShared: return "DomainShared";
    }
    return "Unknown";
}

void append_memory(Suffix& suffix, const ContextBuildRequest& request) {
    std::vector<const MemoryRecord*> records;
    for (const auto& record : request.memory_records) {
        if (record.namespace_id.value.empty() ||
            (record.scope == MemoryScope::PrivateSession && record.namespace_id.value != request.task.task().session_id.value)) continue;
        records.push_back(&record);
    }
    std::stable_sort(records.begin(), records.end(), [](const auto* a, const auto* b) {
        return std::tie(a->scope, a->namespace_id, a->memory_id) < std::tie(b->scope, b->namespace_id, b->memory_id);
    });
    for (const auto* record : records) {
        Value::Object identity{{"scope", scope_name(record->scope)}, {"namespace_id", record->namespace_id.value},
                               {"memory_id", record->memory_id.value}};
        if (!record->evidence_artifacts.empty()) {
            Value::Array ids;
            for (const auto& id : record->evidence_artifacts) ids.emplace_back(id.value);
            identity.emplace("evidence_artifacts", std::move(ids));
        }
        suffix.value("Memory " + canonical(std::move(identity)) + "\n", record->content);
        if (!suffix.complete) break;
    }
}
}  // namespace

DefaultContextBuilder::DefaultContextBuilder(DefaultContextBuilderConfig config) : config_(std::move(config)) {}

Build DefaultContextBuilder::build(const ContextBuildRequest& request) {
    const auto location = request.location == DeploymentLocation::Unknown ? request.capabilities.location : request.location;
    if (location == DeploymentLocation::Cloud && !(request.allow_cloud_upload && request.task.task().allow_cloud_upload)) {
        return Build::failure({core::ErrorCode::PermissionDenied, "Cloud projection requires both task and request authorization"});
    }

    const auto& estimator = config_.token_estimator ? *config_.token_estimator : default_estimator_;
    const auto ceiling = input_ceiling(request, config_.reserve_output_tokens);
    auto remaining = ceiling;
    ContextBuildResult result;
    result.tools = request.tools.to_model_tool_set();
    const auto tool_cost = estimator.estimate_tools(result.tools);
    if (tool_cost > remaining) return Build::failure({core::ErrorCode::BudgetExhausted, "Frozen tool catalog exceeds input budget"});
    remaining -= tool_cost;

    auto prefix = stable_prefix(config_, request, result.tools);
    if (!prefix.empty()) {
        auto message = detail::text_message(MessageRole::System, std::move(prefix));
        const auto cost = estimator.estimate_message(message);
        if (cost > remaining) return Build::failure({core::ErrorCode::BudgetExhausted, "Stable prefix exceeds input budget"});
        remaining -= cost;
        result.messages.push_back(std::move(message));
    }
    result.stable_prefix_message_count = result.messages.size();

    // Reserve in priority order, then emit in transcript order. If any dynamic
    // section needed trimming, all history was lower priority and must be counted.
    Suffix suffix(estimator, remaining);
    if (!suffix.append(detail::text_message(MessageRole::User, goal_text(request.task.task())))) {
        return Build::failure({core::ErrorCode::BudgetExhausted, "Current task goal exceeds remaining input budget"});
    }
    auto instruction = output_instruction(request.output_constraint, request.capabilities.structured_output);
    if (!instruction.empty()) {
        if (request.output_constraint.required) {
            if (!suffix.append(detail::text_message(MessageRole::User, std::move(instruction)))) {
                return Build::failure({core::ErrorCode::BudgetExhausted, "Required output instruction exceeds remaining input budget"});
            }
        } else {
            suffix.optional({}, instruction, false);
        }
    }
    if (request.context_requirements.type() != Value::Type::Null) suffix.value("Context requirements\n", request.context_requirements);
    if (!request.inference_purpose.empty()) suffix.optional("Inference purpose\n", request.inference_purpose, true);
    if (suffix.complete && request.environment_state) {
        const std::set<std::string> no_redactions;
        append_state(suffix, *request.environment_state,
                     location == DeploymentLocation::Cloud ? config_.cloud_redacted_fact_keys : no_redactions);
    }
    if (suffix.complete) append_memory(suffix, request);
    if (suffix.complete) detail::append_history(request, estimator, remaining, result);
    else result.dropped_history_events = request.session_events.size();
    result.messages.insert(result.messages.end(), std::make_move_iterator(suffix.messages.begin()),
                           std::make_move_iterator(suffix.messages.end()));
    result.estimated_input_tokens = ceiling - remaining;
    result.cache_hint = project_cache(request, result.stable_prefix_message_count);
    return Build::success(std::move(result));
}
}  // namespace concrete::modules::context
