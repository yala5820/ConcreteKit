#pragma once

#include <concrete/contracts/core/value.hpp>
#include <concrete/contracts/resource/device_profile.hpp>

#include <string_view>

namespace concrete::modules::resource {

class DeviceProfileLoader {
public:
    static core::Result<concrete::resource::DeviceProfile> from_value(const core::Value& config);
    static core::Result<concrete::resource::DeviceProfile> from_json(std::string_view json_text);
};

}  // namespace concrete::modules::resource
