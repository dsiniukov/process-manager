// Minimal self-contained test runner (no third-party dependencies).
//
// Usage: PM_TEST(name) { PM_CHECK(...); }  and  int main(...) { return pmtest::run(argc, argv); }
// Command line: [--list] [--filter SUBSTRING] [--child PATH]
#pragma once

#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace pmtest {

struct TestCase {
    const char* name;
    void (*function)();
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, void (*function)()) { registry().push_back({name, function}); }
};

/// Thrown by a failed check; caught by the runner.
class Failure : public std::exception {
public:
    explicit Failure(std::string message) : message_(std::move(message)) {}
    const char* what() const noexcept override { return message_.c_str(); }

private:
    std::string message_;
};

[[noreturn]] inline void fail(const char* file, int line, const std::string& message) {
    std::ostringstream text;
    text << file << "(" << line << "): " << message;
    throw Failure(text.str());
}

inline std::vector<std::string>& arguments() {
    static std::vector<std::string> args;
    return args;
}

/// Value following `option` on the command line, or empty.
inline std::string option(const char* option) {
    const std::vector<std::string>& args = arguments();
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == option) {
            return args[i + 1];
        }
    }
    return {};
}

inline int run(int argc, char** argv) {
    arguments().assign(argv + 1, argv + argc);
    if (argc > 1 && std::strcmp(argv[1], "--list") == 0) {
        for (const TestCase& test : registry()) {
            std::printf("%s\n", test.name);
        }
        return 0;
    }
    const std::string filter = option("--filter");

    int passed = 0;
    int failed = 0;
    for (const TestCase& test : registry()) {
        if (!filter.empty() && std::string(test.name).find(filter) == std::string::npos) {
            continue;
        }
        std::printf("[ RUN  ] %s\n", test.name);
        std::fflush(stdout);
        try {
            test.function();
            std::printf("[   OK ] %s\n", test.name);
            ++passed;
        } catch (const std::exception& error) {
            std::printf("[ FAIL ] %s\n         %s\n", test.name, error.what());
            ++failed;
        } catch (...) {
            std::printf("[ FAIL ] %s\n         unknown exception\n", test.name);
            ++failed;
        }
        std::fflush(stdout);
    }
    std::printf("\n%d passed, %d failed\n", passed, failed);
    if (passed + failed == 0) {
        std::printf("no tests matched\n");
        return 1;
    }
    return failed == 0 ? 0 : 1;
}

}  // namespace pmtest

#define PM_TEST(name)                                               \
    static void name();                                             \
    static const ::pmtest::Registrar name##_registrar(#name, name); \
    static void name()

#define PM_FAIL(message) ::pmtest::fail(__FILE__, __LINE__, (message))

#define PM_CHECK(condition)                                                  \
    do {                                                                     \
        if (!(condition)) {                                                  \
            ::pmtest::fail(__FILE__, __LINE__, "check failed: " #condition); \
        }                                                                    \
    } while (0)

#define PM_CHECK_EQ(actual, expected)                                               \
    do {                                                                            \
        const auto pm_actual_ = (actual); /* copies: operands may be temporaries */ \
        const auto pm_expected_ = (expected);                                       \
        if (!(pm_actual_ == pm_expected_)) {                                        \
            std::ostringstream pm_text_;                                            \
            pm_text_ << "check failed: " #actual " == " #expected;                  \
            ::pmtest::fail(__FILE__, __LINE__, pm_text_.str());                     \
        }                                                                           \
    } while (0)

#define PM_CHECK_THROWS(expression, ExceptionType)                                               \
    do {                                                                                         \
        bool pm_thrown_ = false;                                                                 \
        try {                                                                                    \
            (void)(expression);                                                                  \
        } catch (const ExceptionType&) {                                                         \
            pm_thrown_ = true;                                                                   \
        }                                                                                        \
        if (!pm_thrown_) {                                                                       \
            ::pmtest::fail(__FILE__, __LINE__, "expected " #ExceptionType " from " #expression); \
        }                                                                                        \
    } while (0)
