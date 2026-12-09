#pragma once

#include <concrete/contracts/context/context_builder.hpp>
#include <concrete/modules/context/token_estimator.hpp>

namespace concrete::modules::context::detail {

// Append the retained chronological suffix, charging the same estimates returned to the caller.
void append_history(const concrete::context::ContextBuildRequest& request, const ITokenEstimator& estimator,
                    std::uint64_t& remaining, concrete::context::ContextBuildResult& result);

}  // namespace concrete::modules::context::detail
