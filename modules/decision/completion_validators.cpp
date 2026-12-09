#include <concrete/modules/decision/completion_validators.hpp>

#include <set>

namespace concrete::modules::decision {
using concrete::decision::CompletionCheckResult;
using concrete::decision::CompletionStatus;

CompletionCheckResult NonEmptyOutputCompletionValidator::validate(const core::TaskSnapshot&,
                                                                   const core::CompleteProposal& proposal) const {
    auto text = proposal.output.get_if<std::string>();
    if (proposal.output.type() == core::Value::Type::Null || (text && text->empty()))
        return {CompletionStatus::NeedsMoreWork, "Output is empty", {"output"}, {}};
    return {CompletionStatus::Satisfied, {}, {}, {}};
}

EvidenceRequiredCompletionValidator::EvidenceRequiredCompletionValidator(std::size_t min_artifacts, std::vector<std::string> keys)
    : minimum_(min_artifacts), keys_(std::move(keys)) {}
CompletionCheckResult EvidenceRequiredCompletionValidator::validate(const core::TaskSnapshot& task,
                                                                    const core::CompleteProposal& proposal) const {
    CompletionCheckResult result{CompletionStatus::Satisfied, {}, {}, {}};
    std::set<core::ArtifactId> artifacts;
    for (const auto& id : proposal.evidence_artifacts) if (!id.value.empty()) artifacts.insert(id);
    for (auto i = artifacts.size(); i < minimum_; ++i)
        result.missing_evidence.push_back("evidence_artifacts[" + std::to_string(i) + "]");
    for (const auto& key : keys_) {
        if (!task.task().facts.count(key)) result.missing_evidence.push_back(key);
    }
    if (!result.missing_evidence.empty()) {
        result.status = CompletionStatus::NeedsMoreWork;
        result.reason = "Required evidence is missing";
    }
    return result;
}

CompositeCompletionValidator::CompositeCompletionValidator(std::vector<const concrete::decision::ICompletionValidator*> validators)
    : validators_(std::move(validators)) {}
CompletionCheckResult CompositeCompletionValidator::validate(const core::TaskSnapshot& task,
                                                             const core::CompleteProposal& proposal) const {
    CompletionCheckResult result{CompletionStatus::Satisfied, {}, {}, {}};
    for (auto* validator : validators_) {
        auto next = validator ? validator->validate(task, proposal) : CompletionCheckResult{CompletionStatus::Failed,
            "Missing completion validator", {}, core::Error{core::ErrorCode::InvalidArgument, "Null completion validator"}};
        result.missing_evidence.insert(result.missing_evidence.end(), next.missing_evidence.begin(), next.missing_evidence.end());
        if (next.status > result.status) {
            result.status = next.status;
            result.reason = std::move(next.reason);
            result.error = std::move(next.error);
        }
    }
    return result;
}
}  // namespace concrete::modules::decision
