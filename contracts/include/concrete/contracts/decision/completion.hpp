#pragma once

#include <concrete/contracts/core/decision.hpp>
#include <concrete/contracts/core/error.hpp>

#include <optional>
#include <string>
#include <vector>

namespace concrete::decision {

enum class CompletionStatus { Satisfied, NeedsMoreWork, Failed };

struct CompletionCheckResult {
    CompletionStatus status = CompletionStatus::Failed;
    std::string reason;
    std::vector<std::string> missing_evidence;
    std::optional<core::Error> error;
};

class ICompletionValidator {
public:
    virtual ~ICompletionValidator() = default;
    virtual CompletionCheckResult validate(const core::TaskSnapshot& task,
                                           const core::CompleteProposal& proposal) const = 0;
};

}  // namespace concrete::decision
