#pragma once

#include <concrete/contracts/decision/completion.hpp>

namespace concrete::modules::decision {
class NonEmptyOutputCompletionValidator final : public concrete::decision::ICompletionValidator {
public:
    concrete::decision::CompletionCheckResult validate(const core::TaskSnapshot&, const core::CompleteProposal&) const override;
};

class EvidenceRequiredCompletionValidator final : public concrete::decision::ICompletionValidator {
public:
    explicit EvidenceRequiredCompletionValidator(std::size_t min_artifacts = 1, std::vector<std::string> required_fact_keys = {});
    concrete::decision::CompletionCheckResult validate(const core::TaskSnapshot&, const core::CompleteProposal&) const override;
private:
    std::size_t minimum_;
    std::vector<std::string> keys_;
};

class CompositeCompletionValidator final : public concrete::decision::ICompletionValidator {
public:
    // Borrowed validators must outlive this composite.
    explicit CompositeCompletionValidator(std::vector<const concrete::decision::ICompletionValidator*>);
    concrete::decision::CompletionCheckResult validate(const core::TaskSnapshot&, const core::CompleteProposal&) const override;
private:
    std::vector<const concrete::decision::ICompletionValidator*> validators_;
};
}  // namespace concrete::modules::decision
