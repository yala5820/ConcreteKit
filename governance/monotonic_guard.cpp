#include <concrete/governance/monotonic_guard.hpp>
#include <concrete/governance/fingerprint.hpp>

#include <algorithm>

namespace concrete::governance {
using Kind = tool::GuardVerdictKind;
using Code = core::ErrorCode;

bool PermissionAuthorizationPolicy::is_authorized(const tool::GuardContext& context) const {
    const auto& desc = context.descriptor;
    if (desc.tool_id.empty() || desc.tool_id != context.call.tool_id || !allowed_.count(desc.tool_id) ||
        desc.risk_level > max_risk_) return false;
    const auto& granted = context.granted_permissions;
    return std::all_of(desc.required_permissions.begin(), desc.required_permissions.end(),
        [&](const std::string& permission) {
            return !permission.empty() && std::find(granted.begin(), granted.end(), permission) != granted.end();
        });
}

MonotonicGuardChain::MonotonicGuardChain(const IAuthorizationPolicy& policy,
    std::vector<const tool::ISecurityGuard*> guards, Precondition precondition)
    : policy_(policy), guards_(std::move(guards)), precondition_(std::move(precondition)) {}

GuardEvaluationResult MonotonicGuardChain::evaluate(const tool::GuardContext& context, core::SteadyTimePoint now) const {
    const auto fingerprint = tool_call_fingerprint(context.call);
    const bool approved = context.confirmation && context.confirmation->is_valid_for(context.call, fingerprint, now);
    const bool needs_approval = context.confirmation.has_value() ||
        context.descriptor.confirmation_policy == tool::ToolConfirmationPolicy::Required;
    const std::optional<tool::ConfirmationRecord> absent;
    tool::GuardContext checked{context.call, context.descriptor, context.task, context.granted_permissions,
                               context.environment_facts, approved ? context.confirmation : absent};

    const bool authorized = policy_.is_authorized(checked);
    const bool ready = !precondition_ || precondition_(checked);
    std::vector<tool::GuardVerdict> verdicts;
    for (const auto* guard : guards_) {
        if (guard) {
            auto verdict = guard->evaluate(checked);
            if (verdict.guard_name.empty()) verdict.guard_name = guard->name();
            verdicts.push_back(std::move(verdict));
        } else {
            verdicts.push_back({Kind::Deny, "guard-chain", "Missing configured guard", Code::GuardRejected, {}});
        }
    }
    GuardEvaluationResult result{tool::aggregate_guard_verdicts(authorized, ready, !needs_approval || approved, verdicts), {}};
    if (result.outcome.kind == Kind::RequireConfirmation) {
        const auto& guard = result.outcome.deciding_guard;
        result.confirmation_prompt = tool::ConfirmationPromptInfo{
            guard && !guard->guard_name.empty() ? guard->guard_name : "tool-policy",
            guard && guard->confirmation_prompt && !guard->confirmation_prompt->empty()
                ? *guard->confirmation_prompt : "Approve this tool call?",
            fingerprint, context.call.goal_revision, context.call.tool_snapshot_version};
    }
    return result;
}

tool::GuardVerdict RiskPolicyGuard::evaluate(const tool::GuardContext& context) const {
    if (context.descriptor.risk_level > max_risk_)
        return {Kind::Deny, std::string(name()), "Risk exceeds allowed level", Code::GuardRejected, {}};
    if (context.descriptor.risk_level >= confirm_at_ && !context.confirmation)
        return {Kind::RequireConfirmation, std::string(name()), "Elevated risk", Code::ConfirmationRequired,
                "Approve this elevated-risk tool call?"};
    return {Kind::Abstain, std::string(name()), {}, {}, {}};
}

tool::GuardVerdict EnvironmentFactGuard::evaluate(const tool::GuardContext& context) const {
    tool::GuardVerdict result{Kind::Abstain, std::string(name()), {}, {}, {}};
    for (const auto& rule : rules_) {
        const auto it = context.environment_facts.find(rule.key);
        const bool matches = it != context.environment_facts.end() && it->second == rule.value;
        if ((rule.match == EnvironmentFactRule::Match::Required) == matches) continue;
        if (rule.on_violation != Kind::RequireConfirmation)
            return {Kind::Deny, std::string(name()), "Fact rule violated: " + rule.key, Code::GuardRejected, {}};
        if (!context.confirmation && result.kind == Kind::Abstain)
            result = {Kind::RequireConfirmation, std::string(name()), "Fact rule violated: " + rule.key,
                      Code::ConfirmationRequired, rule.prompt};
    }
    return result;
}

}  // namespace concrete::governance
