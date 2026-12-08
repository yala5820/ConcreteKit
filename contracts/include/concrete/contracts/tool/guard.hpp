#pragma once

#include <concrete/contracts/core/task.hpp>
#include <concrete/contracts/tool/types.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace concrete::tool {

enum class GuardVerdictKind { Abstain, Allow, RequireConfirmation, Deny };

struct ConfirmationRecord {
    std::string tool_id;
    std::string tool_version;
    std::string arguments_fingerprint;
    core::GoalRevision goal_revision;
    std::string approved_by;
    bool approved = false;
    core::SteadyTimePoint expires_at{};

    // The host recomputes the fingerprint at submission from the action identity
    // (task, step, operation, snapshot), target and final arguments including host bindings.
    bool is_valid_for(const ToolCall& call, std::string_view expected_fingerprint,
                      core::SteadyTimePoint now) const noexcept {
        return approved && !approved_by.empty() && now < expires_at &&
               !tool_id.empty() && tool_id == call.tool_id &&
               !tool_version.empty() && tool_version == call.tool_version &&
               goal_revision == call.goal_revision && !expected_fingerprint.empty() &&
               arguments_fingerprint == expected_fingerprint;
    }
};

struct GuardVerdict {
    GuardVerdictKind kind = GuardVerdictKind::Deny;
    std::string guard_name;
    std::string reason;
    std::optional<core::ErrorCode> error_code;
    std::optional<std::string> confirmation_prompt;
};

// Borrow these immutable inputs for the duration of evaluate().
struct GuardContext {
    const ToolCall& call;
    const ToolDescriptor& descriptor;
    const core::TaskSnapshot& task;
    const std::vector<std::string>& granted_permissions;
    const core::Value::Object& environment_facts;
    const std::optional<ConfirmationRecord>& confirmation;
};

struct MonotonicGuardOutcome {
    GuardVerdictKind kind = GuardVerdictKind::Deny;
    core::ErrorCode error_code = core::ErrorCode::GuardRejected;
    std::optional<GuardVerdict> deciding_guard;
};

// confirmation_valid means all existing confirmation requirements are satisfied
// (true when none apply). A guard can still request fresh confirmation this pass.
inline MonotonicGuardOutcome aggregate_guard_verdicts(bool explicit_authorization_granted,
        bool preconditions_met, bool confirmation_valid, const std::vector<GuardVerdict>& verdicts) {
    using Kind = GuardVerdictKind;
    using Code = core::ErrorCode;
    const GuardVerdict* prompt = nullptr;
    for (const auto& verdict : verdicts) {
        switch (verdict.kind) {
        case Kind::Allow:
        case Kind::Abstain:
            break;
        case Kind::RequireConfirmation:
            if (!prompt) prompt = &verdict;
            break;
        case Kind::Deny:
        default:
            return {Kind::Deny, Code::GuardRejected, verdict};
        }
    }
    if (!explicit_authorization_granted) return {Kind::Deny, Code::PermissionDenied, {}};
    if (!preconditions_met) return {Kind::Deny, Code::GuardRejected, {}};
    if (prompt) return {Kind::RequireConfirmation, Code::ConfirmationRequired, *prompt};
    if (!confirmation_valid) return {Kind::RequireConfirmation, Code::ConfirmationRequired, {}};
    return {Kind::Allow, Code::Ok, {}};
}

class ISecurityGuard {
public:
    virtual ~ISecurityGuard() = default;
    virtual std::string_view name() const noexcept = 0;
    virtual GuardVerdict evaluate(const GuardContext& context) const = 0;
};

}  // namespace concrete::tool
