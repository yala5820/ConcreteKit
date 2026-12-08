#pragma once

#include <iostream>
#include <string_view>
#include <vector>

namespace concrete::test {

struct Case {
    std::string_view name;
    void (*run)();
};

inline std::vector<Case>& cases() {
    static std::vector<Case> registered;
    return registered;
}

struct Register {
    Register(std::string_view name, void (*run)()) {
        cases().push_back({name, run});
    }
};

inline int& failures() {
    static int count = 0;
    return count;
}

inline void fail(const char* file, int line, const char* expression) {
    ++failures();
    std::cerr << file << ':' << line << ": check failed: " << expression << '\n';
}

inline int run(int argc, char** argv) {
    std::string_view filter;
    if (argc == 3 && std::string_view(argv[1]) == "--filter") {
        filter = argv[2];
    } else if (argc == 2 && std::string_view(argv[1]).find("--filter=") == 0) {
        filter = std::string_view(argv[1]).substr(9);
    } else if (argc != 1) {
        std::cerr << "Usage: " << argv[0] << " [--filter Suite.Name]\n";
        return 2;
    }

    int selected = 0;
    int failed = 0;
    for (const auto& test : cases()) {
        if (test.name.find(filter) == std::string_view::npos) {
            continue;
        }
        ++selected;
        const auto before = failures();
        test.run();
        if (failures() == before) {
            std::cout << "[PASS] " << test.name << '\n';
        } else {
            ++failed;
            std::cerr << "[FAIL] " << test.name << '\n';
        }
    }
    if (selected == 0) {
        std::cerr << "No tests matched '" << filter << "'\n";
        return 1;
    }
    std::cout << selected << " test(s), " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

}  // namespace concrete::test

#define CK_TEST(Suite, Name)                                                        \
    static void ck_test_##Suite##_##Name();                                         \
    static const ::concrete::test::Register ck_register_##Suite##_##Name{           \
        #Suite "." #Name, ck_test_##Suite##_##Name};                                \
    static void ck_test_##Suite##_##Name()

#define CK_EXPECT_TRUE(expr)                                      \
    do {                                                          \
        if (!static_cast<bool>(expr)) {                           \
            ::concrete::test::fail(__FILE__, __LINE__, #expr);    \
        }                                                         \
    } while (false)

#define CK_ASSERT_TRUE(expr)                                      \
    do {                                                          \
        if (!static_cast<bool>(expr)) {                           \
            ::concrete::test::fail(__FILE__, __LINE__, #expr);    \
            return;                                               \
        }                                                         \
    } while (false)

#define CK_EXPECT_FALSE(expr) CK_EXPECT_TRUE(!static_cast<bool>(expr))
#define CK_EXPECT_EQ(left, right) CK_EXPECT_TRUE((left) == (right))
#define CK_EXPECT_NE(left, right) CK_EXPECT_TRUE((left) != (right))
#define CK_ASSERT_EQ(left, right) CK_ASSERT_TRUE((left) == (right))
