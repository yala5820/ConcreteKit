#include <concrete/contracts/version.hpp>

#include "ck_test.hpp"

CK_TEST(Contracts, Version) {
    static_assert(concrete::sdk_version == "0.1.0");
}
