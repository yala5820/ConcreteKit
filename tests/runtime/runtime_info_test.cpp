#include <concrete/runtime/runtime_info.hpp>

#include <concrete/contracts/version.hpp>

#include "ck_test.hpp"

CK_TEST(Runtime, Version) {
    CK_EXPECT_EQ(concrete::runtime_version(), concrete::sdk_version);
}
