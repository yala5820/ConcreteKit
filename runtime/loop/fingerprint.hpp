#pragma once

#include <concrete/contracts/core/decision.hpp>

namespace concrete::runtime::detail {
std::string action_fingerprint(const core::Decision& decision);
}
