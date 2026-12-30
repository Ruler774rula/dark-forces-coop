// Minimal, dependency-free C++20 test framework for the dark-forces-coop suite.
//
// Usage:
//     #include "test_framework.h"
//     TEST("what the test proves") {
//         CHECK(1 + 1 == 2);
//         CHECK_EQ(value, 42);
//     }
//     DFTEST_MAIN
//
// Every test body runs isolated: an exception (including REQUIRE failures)
// aborts only that test. The process exits non-zero when any check failed.
#pragma once

#include <chrono>
#include <cstdio>
#include <exception>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace dftest {

class AbortTest final : public std::exception {
public:
    [[nodiscard]] const char* what() const noexcept override { return "test aborted by REQUIRE"; }
};

struct State {
    int checks{};
    int failures{};
    bool currentFailed{};
};

inline State& state() {
    static State value;
    return value;
}

inline void reportFailure(const char* file, int line, const std::string& what) {
    ++state().failures;
    state().currentFailed = true;
    std::printf("    FAIL %s:%d: %s\n", file, line, what.c_str());
    std::fflush(stdout);
}

// Renders a value for failure messages. Streams when possible, otherwise falls
// back to the underlying integer of enums and a placeholder for opaque types.
template<class T>
std::string repr(const T& value) {
    using U = std::remove_cvref_t<T>;
    if constexpr (std::is_same_v<U, bool>) {
        return value ? "true" : "false";
    } else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) {
        return "\"" + std::string(value) + "\"";
    } else if constexpr (std::is_array_v<U> && std::is_same_v<std::remove_cv_t<std::remove_extent_t<U>>, char>) {
        return "\"" + std::string(value) + "\"";
    } else if constexpr (std::is_pointer_v<U> && std::is_same_v<std::remove_cv_t<std::remove_pointer_t<U>>, char>) {
        return value ? "\"" + std::string(value) + "\"" : "(null)";
    } else if constexpr (std::is_enum_v<U>) {
        using I = std::underlying_type_t<U>;
        if constexpr (std::is_signed_v<I>) {
            return std::to_string(static_cast<long long>(static_cast<I>(value)));
        } else {
            return std::to_string(static_cast<unsigned long long>(static_cast<I>(value)));
        }
    } else if constexpr (std::is_arithmetic_v<U>) {
        if constexpr (std::is_signed_v<U>) {
            return std::to_string(static_cast<long long>(value));
        } else {
            return std::to_string(static_cast<unsigned long long>(value));
        }
    } else if constexpr (requires(std::ostream& stream, const U& item) { stream << item; }) {
        std::ostringstream stream;
        stream << value;
        return stream.str();
    } else {
        return "<unprintable>";
    }
}

template<class... Ts>
std::string describe(const Ts&... parts) {
    std::ostringstream stream;
    (stream << ... << parts);
    return stream.str();
}

struct TestCase {
    const char* name;
    void (*run)();
};

inline std::vector<TestCase>& cases() {
    static std::vector<TestCase> list;
    return list;
}

struct Registrar {
    Registrar(const char* name, void (*run)()) { cases().push_back({name, run}); }
};

inline int runAll(int argc, char** argv) {
    std::string filter;
    bool list = false;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument(argv[i]);
        if (argument == "--list") {
            list = true;
        } else if (argument.starts_with("--filter=")) {
            filter = std::string(argument.substr(9));
        } else {
            std::printf("unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    std::vector<const TestCase*> selected;
    for (const auto& item : cases()) {
        if (filter.empty() || std::string_view(item.name).find(filter) != std::string_view::npos) {
            selected.push_back(&item);
        }
    }
    if (list) {
        for (const auto* item : selected) std::printf("%s\n", item->name);
        return 0;
    }

    std::printf("Running %zu test case(s)\n", selected.size());
    std::fflush(stdout);
    int failedTests = 0;
    int totalChecks = 0;
    for (const auto* item : selected) {
        state().checks = 0;
        state().currentFailed = false;
        std::printf("[ RUN      ] %s\n", item->name);
        std::fflush(stdout);
        const auto started = std::chrono::steady_clock::now();
        try {
            item->run();
        } catch (const AbortTest&) {
            // REQUIRE already reported the failure.
        } catch (const std::exception& error) {
            reportFailure("<test>", 0, describe("unhandled exception: ", error.what()));
        } catch (...) {
            reportFailure("<test>", 0, "unhandled non-standard exception");
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        totalChecks += state().checks;
        if (state().currentFailed) {
            ++failedTests;
            std::printf("[     FAIL ] %s (%lld ms)\n", item->name, static_cast<long long>(elapsed));
        } else {
            std::printf("[      OK  ] %s (%lld ms, %d checks)\n", item->name,
                static_cast<long long>(elapsed), state().checks);
        }
        std::fflush(stdout);
    }
    std::printf("\n%zu tests | %d checks | %d failed\n", selected.size(), totalChecks, failedTests);
    return failedTests == 0 ? 0 : 1;
}

} // namespace dftest

#define DFTEST_CAT2(a, b) a##b
#define DFTEST_CAT(a, b) DFTEST_CAT2(a, b)

#define TEST(description)                                                                    \
    static void DFTEST_CAT(dftest_case_, __LINE__)();                                        \
    static ::dftest::Registrar DFTEST_CAT(dftest_registrar_, __LINE__)(                       \
        description, &DFTEST_CAT(dftest_case_, __LINE__));                                   \
    static void DFTEST_CAT(dftest_case_, __LINE__)()

#define CHECK(expression)                                                                    \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!(expression)) ::dftest::reportFailure(__FILE__, __LINE__, "CHECK(" #expression ")"); \
    } while (false)

#define CHECK_FALSE(expression)                                                              \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (expression) ::dftest::reportFailure(__FILE__, __LINE__, "CHECK_FALSE(" #expression ")"); \
    } while (false)

#define CHECK_MSG(expression, text)                                                          \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!(expression)) ::dftest::reportFailure(__FILE__, __LINE__,                       \
            std::string("CHECK(" #expression "): ") + ::dftest::describe(text));             \
    } while (false)

#define REQUIRE(expression)                                                                  \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!(expression)) {                                                                 \
            ::dftest::reportFailure(__FILE__, __LINE__, "REQUIRE(" #expression ")");         \
            throw ::dftest::AbortTest{};                                                     \
        }                                                                                    \
    } while (false)

#define CHECK_EQ(actual, expected)                                                           \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        const auto dftest_actual = (actual);                                                 \
        const auto dftest_expected = (expected);                                             \
        if (!(dftest_actual == dftest_expected)) {                                           \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_EQ(" #actual ", " #expected ") expected ") +              \
                    ::dftest::repr(dftest_expected) + ", got " + ::dftest::repr(dftest_actual)); \
        }                                                                                    \
    } while (false)

#define REQUIRE_EQ(actual, expected)                                                         \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        const auto dftest_actual = (actual);                                                 \
        const auto dftest_expected = (expected);                                             \
        if (!(dftest_actual == dftest_expected)) {                                           \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("REQUIRE_EQ(" #actual ", " #expected ") expected ") +            \
                    ::dftest::repr(dftest_expected) + ", got " + ::dftest::repr(dftest_actual)); \
            throw ::dftest::AbortTest{};                                                     \
        }                                                                                    \
    } while (false)

#define CHECK_NE(actual, unexpected)                                                         \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        const auto dftest_actual = (actual);                                                 \
        const auto dftest_unexpected = (unexpected);                                         \
        if (dftest_actual == dftest_unexpected) {                                            \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_NE(" #actual ", " #unexpected ") both ") +                \
                    ::dftest::repr(dftest_actual));                                          \
        }                                                                                    \
    } while (false)

#define CHECK_LT(left, right)                                                                \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!((left) < (right))) {                                                           \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_LT(" #left " < " #right ") got ") +                       \
                    ::dftest::repr(left) + " vs " + ::dftest::repr(right));                  \
        }                                                                                    \
    } while (false)

#define CHECK_LE(left, right)                                                                \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!((left) <= (right))) {                                                          \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_LE(" #left " <= " #right ") got ") +                      \
                    ::dftest::repr(left) + " vs " + ::dftest::repr(right));                  \
        }                                                                                    \
    } while (false)

#define CHECK_GT(left, right)                                                                \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!((left) > (right))) {                                                           \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_GT(" #left " > " #right ") got ") +                       \
                    ::dftest::repr(left) + " vs " + ::dftest::repr(right));                  \
        }                                                                                    \
    } while (false)

#define CHECK_GE(left, right)                                                                \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!((left) >= (right))) {                                                          \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_GE(" #left " >= " #right ") got ") +                      \
                    ::dftest::repr(left) + " vs " + ::dftest::repr(right));                  \
        }                                                                                    \
    } while (false)

#define REQUIRE_LT(left, right)                                                              \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if (!((left) < (right))) {                                                           \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("REQUIRE_LT(" #left " < " #right ") got ") +                     \
                    ::dftest::repr(left) + " vs " + ::dftest::repr(right));                  \
            throw ::dftest::AbortTest{};                                                     \
        }                                                                                    \
    } while (false)

#define CHECK_NULL(value)                                                                    \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if ((value) != nullptr) ::dftest::reportFailure(__FILE__, __LINE__, "CHECK_NULL(" #value ")"); \
    } while (false)

#define CHECK_NOT_NULL(value)                                                                \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        if ((value) == nullptr) ::dftest::reportFailure(__FILE__, __LINE__, "CHECK_NOT_NULL(" #value ")"); \
    } while (false)

#define CHECK_NEAR(actual, expected, tolerance)                                              \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        const long double dftest_delta = static_cast<long double>(actual) -                  \
            static_cast<long double>(expected);                                              \
        if (!(dftest_delta <= static_cast<long double>(tolerance) &&                         \
              dftest_delta >= -static_cast<long double>(tolerance))) {                        \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                std::string("CHECK_NEAR(" #actual ", " #expected ") delta ") +                \
                    ::dftest::repr(static_cast<double>(dftest_delta)));                      \
        }                                                                                    \
    } while (false)

#define CHECK_THROWS(expression)                                                             \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        bool dftest_threw = false;                                                           \
        try {                                                                                \
            (void)(expression);                                                              \
        } catch (...) {                                                                      \
            dftest_threw = true;                                                             \
        }                                                                                    \
        if (!dftest_threw) ::dftest::reportFailure(__FILE__, __LINE__, "CHECK_THROWS(" #expression ")"); \
    } while (false)

#define CHECK_NOTHROW(expression)                                                            \
    do {                                                                                     \
        ++::dftest::state().checks;                                                          \
        bool dftest_threw = false;                                                           \
        try {                                                                                \
            (void)(expression);                                                              \
        } catch (...) {                                                                      \
            dftest_threw = true;                                                             \
        }                                                                                    \
        if (dftest_threw) ::dftest::reportFailure(__FILE__, __LINE__, "CHECK_NOTHROW(" #expression ")"); \
    } while (false)

#define DFTEST_MAIN                                                                          \
    int main(int argc, char** argv) { return ::dftest::runAll(argc, argv); }
