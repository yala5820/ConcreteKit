#pragma once
#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/value.hpp>
#include <string_view>

namespace concrete::modules::model::detail {
core::Result<core::Value> parse_json(std::string_view);
core::Result<std::string> encode_json(const core::Value&);
}  // namespace concrete::modules::model::detail
