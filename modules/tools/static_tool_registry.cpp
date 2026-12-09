#include <concrete/modules/tools/static_tool_registry.hpp>

#include <algorithm>

namespace concrete::modules::tools {

core::Result<StaticToolRegistry> StaticToolRegistry::create(std::vector<tool::ToolDescriptor> descriptors,
                                                            core::ToolSnapshotVersion base_version) {
    auto catalog = tool::ToolSnapshot::create(base_version, descriptors);
    if (!catalog.ok()) return core::Result<StaticToolRegistry>::failure(catalog.error());
    return core::Result<StaticToolRegistry>::success(StaticToolRegistry(std::move(catalog).value()));
}

const tool::ToolDescriptor* StaticToolRegistry::find(std::string_view tool_id) const {
    return catalog_.find(tool_id);
}

core::Result<tool::ToolSnapshot> StaticToolRegistry::snapshot(const tool::ToolSelectionFilter& filter) const {
    auto contains = [](const auto& entries, const std::string& key) {
        return !key.empty() && std::find(entries.begin(), entries.end(), key) != entries.end();
    };
    std::vector<tool::ToolDescriptor> selected;
    for (const auto& tool : catalog_.tools()) {
        if (contains(filter.allowed_tool_ids, tool.tool_id) && tool.risk_level <= filter.max_risk_level &&
            std::all_of(tool.required_permissions.begin(), tool.required_permissions.end(),
                        [&](const auto& p) { return contains(filter.granted_permissions, p); }))
            selected.push_back(tool);
    }
    return tool::ToolSnapshot::create(catalog_.version(), selected);
}

}  // namespace concrete::modules::tools
