#pragma once

#include <concrete/contracts/tool/pipeline.hpp>

#include <functional>
#include <set>
#include <utility>

namespace concrete::governance {

class IAuthorizationPolicy {
public:
    virtual ~IAuthorizationPolicy() = default;
    virtual bool is_authorized(const tool::GuardContext&) const = 0;
};

class PermissionAuthorizationPolicy final : public IAuthorizationPolicy {
public:
    explicit PermissionAuthorizationPolicy(std::set<std::string> allowed_tool_ids = {},
        tool::ToolRiskLevel max_risk_level = tool::ToolRiskLevel::Low)
        : allowed_(std::move(allowed_tool_ids)), max_risk_(max_risk_level) {}
    bool is_authorized(const tool::GuardContext&) const override;
private:
    std::set<std::string> allowed_;
    tool::ToolRiskLevel max_risk_;
};

struct GuardEvaluationResult {
    tool::MonotonicGuardOutcome outcome;
    std::optional<tool::ConfirmationPromptInfo> confirmation_prompt;
};

class MonotonicGuardChain {
public:
    using Precondition = std::function<bool(const tool::GuardContext&)>;
    // Policy and guards are borrowed from the composition root.
    explicit MonotonicGuardChain(const IAuthorizationPolicy& policy,
        std::vector<const tool::ISecurityGuard*> guards = {}, Precondition precondition = {});
    GuardEvaluationResult evaluate(const tool::GuardContext&, core::SteadyTimePoint now) const;
private:
    const IAuthorizationPolicy& policy_;
    std::vector<const tool::ISecurityGuard*> guards_;
    Precondition precondition_;
};

// The chain exposes only a validated confirmation to guards.
class RiskPolicyGuard final : public tool::ISecurityGuard {
public:
    RiskPolicyGuard(tool::ToolRiskLevel max_allowed_risk, tool::ToolRiskLevel confirm_at_or_above)
        : max_risk_(max_allowed_risk), confirm_at_(confirm_at_or_above) {}
    std::string_view name() const noexcept override { return "risk-policy"; }
    tool::GuardVerdict evaluate(const tool::GuardContext&) const override;
private:
    tool::ToolRiskLevel max_risk_, confirm_at_;
};

struct EnvironmentFactRule {
    enum class Match { Required, Forbidden };
    std::string key;
    core::Value value;
    Match match = Match::Required;
    tool::GuardVerdictKind on_violation = tool::GuardVerdictKind::Deny;
    std::string prompt{};
};

class EnvironmentFactGuard final : public tool::ISecurityGuard {
public:
    explicit EnvironmentFactGuard(std::vector<EnvironmentFactRule> rules) : rules_(std::move(rules)) {}
    std::string_view name() const noexcept override { return "environment-facts"; }
    tool::GuardVerdict evaluate(const tool::GuardContext&) const override;
private:
    std::vector<EnvironmentFactRule> rules_;
};

}  // namespace concrete::governance
