#include <concrete/runtime/pipeline/pipeline_info.hpp>

#include <concrete/contracts/version.hpp>

#include "ck_test.hpp"

CK_TEST(Pipeline, Version) {
    CK_ASSERT_EQ(concrete::pipeline_version(), concrete::sdk_version);
}
