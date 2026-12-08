#include <concrete/runtime/pipeline/pipeline_info.hpp>

#include <concrete/contracts/version.hpp>

namespace concrete {

std::string_view pipeline_version() noexcept {
    return sdk_version;
}

}  // namespace concrete
