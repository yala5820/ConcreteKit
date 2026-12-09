#pragma once

#include <concrete/contracts/tool/types.hpp>

#include <string>

namespace concrete::governance {

std::string tool_call_fingerprint(const tool::ToolCall& call);

}  // namespace concrete::governance
