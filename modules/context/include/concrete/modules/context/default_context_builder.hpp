#pragma once

#include <concrete/contracts/context/context_builder.hpp>
#include <concrete/modules/context/token_estimator.hpp>

#include <set>
#include <string>
#include <vector>

namespace concrete::modules::context {

struct DefaultContextBuilderConfig {
    std::string system_prompt{};
    std::vector<std::string> static_knowledge_blocks{};
    const ITokenEstimator* token_estimator = nullptr;  // Borrowed for the builder's lifetime.
    std::uint64_t reserve_output_tokens = 256;
    bool render_tools_in_prompt_when_unsupported = true;
    std::set<std::string> cloud_redacted_fact_keys{};
};

class DefaultContextBuilder final : public concrete::context::IContextBuilder {
public:
    explicit DefaultContextBuilder(DefaultContextBuilderConfig config = {});
    core::Result<concrete::context::ContextBuildResult> build(const concrete::context::ContextBuildRequest& request) override;

private:
    DefaultContextBuilderConfig config_;
    CharBudgetTokenEstimator default_estimator_;
};

}  // namespace concrete::modules::context
