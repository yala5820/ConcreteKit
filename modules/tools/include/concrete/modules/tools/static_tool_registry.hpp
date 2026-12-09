#pragma once

#include <concrete/contracts/tool/registry.hpp>

namespace concrete::modules::tools {

class StaticToolRegistry final : public tool::IToolRegistry {
public:
    static core::Result<StaticToolRegistry> create(std::vector<tool::ToolDescriptor> descriptors,
        core::ToolSnapshotVersion base_version = core::ToolSnapshotVersion{1});
    const tool::ToolDescriptor* find(std::string_view tool_id) const override;
    core::Result<tool::ToolSnapshot> snapshot(const tool::ToolSelectionFilter& filter) const override;
private:
    explicit StaticToolRegistry(tool::ToolSnapshot catalog) : catalog_(std::move(catalog)) {}
    tool::ToolSnapshot catalog_;
};

}  // namespace concrete::modules::tools
