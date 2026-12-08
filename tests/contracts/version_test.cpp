#include <concrete/contracts/version.hpp>

#include "ck_test.hpp"

CK_TEST(Contracts, Version) {
    static_assert(!concrete::sdk_version.empty());
    CK_EXPECT_NE(concrete::sdk_version, "");
}
