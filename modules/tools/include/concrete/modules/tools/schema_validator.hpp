#pragma once

#include <concrete/contracts/core/result.hpp>
#include <concrete/contracts/core/value.hpp>

namespace concrete::modules::tools {

class SchemaValidator {
public:
    static core::Result<void> validate(const core::Value& schema, const core::Value& instance);
};

}  // namespace concrete::modules::tools
