#pragma once

#include <concrete/contracts/tool/types.hpp>

#include <cstddef>
#include <set>
#include <utility>

namespace concrete::modules::tools {

class IToolResultRenderer {
public:
    virtual ~IToolResultRenderer() = default;
    virtual tool::ModelToolView render(const tool::ToolCall&, const tool::OperationReceipt&) const = 0;
};

class DefaultToolResultRenderer final : public IToolResultRenderer {
public:
    explicit DefaultToolResultRenderer(std::size_t max_rendered_bytes = 4096, std::set<std::string> redacted_keys = {})
        : max_bytes_(max_rendered_bytes), redacted_keys_(std::move(redacted_keys)) {}
    tool::ModelToolView render(const tool::ToolCall&, const tool::OperationReceipt&) const override;
private:
    std::size_t max_bytes_;
    std::set<std::string> redacted_keys_;
};

}  // namespace concrete::modules::tools
