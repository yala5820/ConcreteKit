#pragma once

#include <concrete/contracts/model/types.hpp>

#include <string>
#include <utility>

namespace concrete::modules::context::detail {

std::string utf8_text(std::string text);
std::string canonical(const core::Value& value);
std::string tool_catalog(const model::ModelToolSet& tools);

inline model::Message text_message(model::MessageRole role, std::string text) {
    return {role, {model::TextPart{utf8_text(std::move(text))}}, {}, {}};
}

}  // namespace concrete::modules::context::detail
