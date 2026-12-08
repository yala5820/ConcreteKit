#include <concrete/api/api_info.hpp>

#include "ck_test.hpp"

CK_TEST(Api, Version) {
    static_assert(concrete::api_version == concrete::sdk_version);
    CK_EXPECT_FALSE(concrete::api_version.empty());
}
