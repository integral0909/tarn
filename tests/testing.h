#pragma once

// A small test framework: TEST(group, name) registers a case, CHECK macros
// record failures and continue, REQUIRE macros stop the current case.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace testing {

struct Case {
    const char* group;
    const char* name;
    std::function<void()> fn;
};

std::vector<Case>& registry();
void fail(const char* file, int line, const std::string& msg);
std::string data_dir();
// A fresh empty directory under the system temp dir, removed at exit.
std::string temp_dir(const std::string& tag);

struct Registrar {
    Registrar(const char* g, const char* n, std::function<void()> f) { registry().push_back({g, n, std::move(f)}); }
};

struct RequireFailed {};

// 32-bit random generator with the same result type on every platform
// (std::mt19937::result_type is 64 bits wide on some libraries).
struct Rng {
    using result_type = std::uint32_t;
    explicit Rng(std::uint32_t seed) : engine(seed) {}
    static constexpr result_type min() { return 0; }
    static constexpr result_type max() { return 0xFFFFFFFFu; }
    result_type operator()() { return static_cast<result_type>(engine()); }
    std::mt19937 engine;
};

template <class A, class B>
std::string describe(const A& a, const B& b) {
    std::ostringstream os;
    os << "got [" << a << "] expected [" << b << "]";
    return os.str();
}

}  // namespace testing

#define TEST_CAT2(a, b) a##b
#define TEST_CAT(a, b) TEST_CAT2(a, b)
#define TEST(group, name)                                                                \
    static void TEST_CAT(test_fn_, TEST_CAT(group, TEST_CAT(_, name)))();                \
    static ::testing::Registrar TEST_CAT(test_reg_, TEST_CAT(group, TEST_CAT(_, name)))( \
        #group, #name, &TEST_CAT(test_fn_, TEST_CAT(group, TEST_CAT(_, name))));         \
    static void TEST_CAT(test_fn_, TEST_CAT(group, TEST_CAT(_, name)))()

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) ::testing::fail(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

#define REQUIRE(cond)                                                  \
    do {                                                               \
        if (!(cond)) {                                                 \
            ::testing::fail(__FILE__, __LINE__, "REQUIRE(" #cond ")"); \
            throw ::testing::RequireFailed{};                          \
        }                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                               \
    do {                                                                                             \
        const auto check_a_ = (a);                                                                   \
        const auto check_b_ = (b);                                                                   \
        if (!(check_a_ == check_b_))                                                                 \
            ::testing::fail(__FILE__, __LINE__,                                                      \
                            "CHECK_EQ(" #a ", " #b "): " + ::testing::describe(check_a_, check_b_)); \
    } while (0)

#define REQUIRE_EQ(a, b)                                                                               \
    do {                                                                                               \
        const auto check_a_ = (a);                                                                     \
        const auto check_b_ = (b);                                                                     \
        if (!(check_a_ == check_b_)) {                                                                 \
            ::testing::fail(__FILE__, __LINE__,                                                        \
                            "REQUIRE_EQ(" #a ", " #b "): " + ::testing::describe(check_a_, check_b_)); \
            throw ::testing::RequireFailed{};                                                          \
        }                                                                                              \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                                          \
    do {                                                                                               \
        double check_a_ = (a);                                                                         \
        double check_b_ = (b);                                                                         \
        if (!(std::fabs(check_a_ - check_b_) <= (eps)))                                                \
            ::testing::fail(__FILE__, __LINE__,                                                        \
                            "CHECK_NEAR(" #a ", " #b "): " + ::testing::describe(check_a_, check_b_)); \
    } while (0)

#define CHECK_THROWS(expr)                                                           \
    do {                                                                             \
        bool threw_ = false;                                                         \
        try {                                                                        \
            (void)(expr);                                                            \
        } catch (...) {                                                              \
            threw_ = true;                                                           \
        }                                                                            \
        if (!threw_) ::testing::fail(__FILE__, __LINE__, "CHECK_THROWS(" #expr ")"); \
    } while (0)
