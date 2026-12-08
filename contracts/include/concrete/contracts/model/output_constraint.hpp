#pragma once

#include <concrete/contracts/core/value.hpp>
#include <concrete/contracts/model/capabilities.hpp>

#include <string>

namespace concrete::model {

enum class OutputConstraintMode { FreeText, JsonObject, JsonSchema, SamplingGrammar };

struct OutputConstraint {
    OutputConstraintMode mode = OutputConstraintMode::FreeText;
    core::Value schema;   // JsonSchema
    std::string grammar;  // SamplingGrammar, in the selected backend's dialect.
    bool required = true;

    // A supported mode still requires checking the specific schema or grammar.
    constexpr CapabilitySupport mode_support(const StructuredOutputCapabilities& caps) const noexcept {
        switch (mode) {
        case OutputConstraintMode::FreeText: return CapabilitySupport::Supported;
        case OutputConstraintMode::JsonObject: return caps.json_object;
        case OutputConstraintMode::JsonSchema: return caps.json_schema_subset;
        case OutputConstraintMode::SamplingGrammar: return caps.sampling_grammar;
        }
        return CapabilitySupport::Unknown;
    }
};

}  // namespace concrete::model
