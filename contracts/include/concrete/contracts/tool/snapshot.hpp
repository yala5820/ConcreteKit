#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/model/types.hpp>
#include <concrete/contracts/tool/types.hpp>

#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace concrete::tool {

// Publish one owning snapshot per step. Changes to a published binding require
// a new version. Preserve registry order for deterministic model prefixes.
class ToolSnapshot {
public:
    ToolSnapshot() = default;  // Empty tool set at revision zero.

    static core::Result<ToolSnapshot> create(core::ToolSnapshotVersion version,
                                            const std::vector<ToolDescriptor>& tools) {
        std::unordered_set<std::string_view> ids;
        for (const auto& tool : tools) {
            if (tool.tool_id.empty() || tool.tool_version.empty() || !ids.insert(tool.tool_id).second) {
                return core::Result<ToolSnapshot>::failure({core::ErrorCode::InvalidArgument,
                    "Tool bindings require unique nonempty IDs and nonempty versions"});
            }
        }
        ToolSnapshot snapshot;
        snapshot.version_ = version;
        snapshot.tools_ = tools;
        return core::Result<ToolSnapshot>::success(std::move(snapshot));
    }

    core::ToolSnapshotVersion version() const noexcept { return version_; }
    const std::vector<ToolDescriptor>& tools() const & noexcept { return tools_; }
    const std::vector<ToolDescriptor>& tools() const && = delete;

    const ToolDescriptor* find(std::string_view tool_id) const & noexcept {
        for (const auto& tool : tools_) {
            if (tool.tool_id == tool_id) return &tool;
        }
        return nullptr;
    }
    const ToolDescriptor* find(std::string_view) const && = delete;

    model::ModelToolSet to_model_tool_set() const {
        model::ModelToolSet result{version_, {}};
        result.tools.reserve(tools_.size());
        for (const auto& tool : tools_) {
            result.tools.push_back({tool.tool_id, tool.description, tool.input_schema, tool.tool_version});
        }
        return result;
    }

private:
    core::ToolSnapshotVersion version_;
    std::vector<ToolDescriptor> tools_;
};

}  // namespace concrete::tool
