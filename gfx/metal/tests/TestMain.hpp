// Minimal self-registering unit test harness (no third-party dependency).
// SPDX-License-Identifier: GPL-2.0-only
#ifndef ANYPS5_GFX_METAL_TESTS_TESTMAIN_HPP
#define ANYPS5_GFX_METAL_TESTS_TESTMAIN_HPP
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace MetalTests {
struct Case {
    const char* name;
    std::function<void()> body;
};
inline std::vector<Case>& Registry() {
    static std::vector<Case> cases;
    return cases;
}
struct Register {
    Register(const char* name, std::function<void()> body) { Registry().push_back({name, std::move(body)}); }
};
struct Failure {
    std::string message;
};
template <typename T>
auto Show(const T& v) {
    if constexpr (std::is_enum_v<T>) return static_cast<long long>(v);
    else if constexpr (std::is_same_v<T, bool>) return v ? "true" : "false";
    else if constexpr (std::is_integral_v<T>) return static_cast<long long>(v);
    else return v;
}
inline int& Checks() {
    static int checks = 0;
    return checks;
}
}

#define MT_CONCAT2(a, b) a##b
#define MT_CONCAT(a, b) MT_CONCAT2(a, b)
#define TEST(name)                                                                       \
    static void MT_CONCAT(test_, name)();                                                \
    static MetalTests::Register MT_CONCAT(register_, name)(#name, MT_CONCAT(test_, name)); \
    static void MT_CONCAT(test_, name)()
#define CHECK(cond)                                                                                           \
    do {                                                                                                      \
        ++MetalTests::Checks();                                                                               \
        if (!(cond)) {                                                                                        \
            std::ostringstream mt_s;                                                                          \
            mt_s << __FILE__ << ":" << __LINE__ << ": CHECK(" #cond ") failed";                               \
            throw MetalTests::Failure{mt_s.str()};                                                            \
        }                                                                                                     \
    } while (0)
#define CHECK_EQ(a, b)                                                                                        \
    do {                                                                                                      \
        ++MetalTests::Checks();                                                                               \
        const auto mt_a = (a);                                                                                \
        const auto mt_b = (b);                                                                                \
        if (!(mt_a == mt_b)) {                                                                                \
            std::ostringstream mt_s;                                                                          \
            mt_s << __FILE__ << ":" << __LINE__ << ": CHECK_EQ(" #a ", " #b ") failed: " << MetalTests::Show(mt_a) << " vs " << MetalTests::Show(mt_b); \
            throw MetalTests::Failure{mt_s.str()};                                                            \
        }                                                                                                     \
    } while (0)
#define CHECK_THROWS(expr)                                                                                    \
    do {                                                                                                      \
        ++MetalTests::Checks();                                                                               \
        bool mt_threw = false;                                                                                \
        try {                                                                                                 \
            (void)(expr);                                                                                     \
        } catch (const std::exception&) {                                                                     \
            mt_threw = true;                                                                                  \
        }                                                                                                     \
        if (!mt_threw) {                                                                                      \
            std::ostringstream mt_s;                                                                          \
            mt_s << __FILE__ << ":" << __LINE__ << ": CHECK_THROWS(" #expr ") did not throw";                 \
            throw MetalTests::Failure{mt_s.str()};                                                            \
        }                                                                                                     \
    } while (0)
#endif
