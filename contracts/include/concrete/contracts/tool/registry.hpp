#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/tool/snapshot.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace concrete::tool {

struct ToolSelectionFilter {
    std::vector<std::string> allowed_tool_ids;  // Empty exposes no tools.
    std::vector<std::string> granted_permissions;
    ToolRiskLevel max_risk_level = ToolRiskLevel::Low;
};

// Catalog assembled by the product at build time. Descriptors returned by
// find live with the registry. Selection grants visibility only.
class IToolRegistry {
public:
    virtual ~IToolRegistry() = default;
    virtual const ToolDescriptor* find(std::string_view tool_id) const = 0;
    virtual core::Result<ToolSnapshot> snapshot(const ToolSelectionFilter& filter) const = 0;
};

}  // namespace concrete::tool
