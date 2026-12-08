#include <concrete/runtime/runtime_info.hpp>

#include <concrete/contracts/version.hpp>

namespace concrete {

std::string_view runtime_version() noexcept {
    return sdk_version;
}

}  // namespace concrete
