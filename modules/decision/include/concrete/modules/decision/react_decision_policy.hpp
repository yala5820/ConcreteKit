#pragma once

#include <concrete/contracts/decision/policy.hpp>
#include <concrete/contracts/model/output_constraint.hpp>
#include <map>
#include <mutex>
#include <set>

namespace concrete::modules::decision {
struct ReactPolicyConfig {
    std::string default_inference_purpose = "reason";
    concrete::model::OutputConstraint output_constraint{};
    core::Value context_requirements{};
    bool allow_empty_final_text = false;
};
class ReactDecisionPolicy final : public concrete::decision::IDecisionPolicy {
public:
    explicit ReactDecisionPolicy(ReactPolicyConfig config = {});
    core::Result<core::Decision> decide(const concrete::decision::DecisionInput&) override;
private:
    struct Progress {
        std::uint64_t step = 0;
        std::set<core::OperationId> consumed;
    };
    bool allow_empty_final_text_;
    core::InferProposal infer_;
    std::mutex mutex_;
    std::map<core::TaskId, Progress> progress_;
};
}  // namespace concrete::modules::decision
