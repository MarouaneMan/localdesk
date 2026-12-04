// A minimal test runner: TEST(name) { ... } registers a test; CHECK and CHECK_EQ record
// failures and keep going; REQUIRE stops the test.
#pragma once

#include <format>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace test {

struct Case {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<Case>& cases() {
    static std::vector<Case> c;
    return c;
}

inline int& failures() {
    static int f = 0;
    return f;
}

struct Register {
    Register(const char* name, std::function<void()> fn) { cases().push_back({name, std::move(fn)}); }
};

struct Abort {};

template <class T>
std::string show(const T& v) {
    if constexpr (requires(std::ostream& o) { o << v; }) {
        std::ostringstream s;
        s << v;
        return s.str();
    } else {
        return "<value>";
    }
}

inline void fail(const char* file, int line, const std::string& what) {
    failures()++;
    std::cerr << "  " << file << ":" << line << ": " << what << "\n";
}

}  // namespace test

#define TEST_CAT2(a, b) a##b
#define TEST_CAT(a, b) TEST_CAT2(a, b)
#define TEST(name)                                                      \
    static void name();                                                 \
    static test::Register TEST_CAT(reg_, name)(#name, name);            \
    static void name()

#define CHECK(cond) \
    do {            \
        if (!(cond)) test::fail(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

#define REQUIRE(cond)                                                       \
    do {                                                                    \
        if (!(cond)) {                                                      \
            test::fail(__FILE__, __LINE__, "REQUIRE(" #cond ")");           \
            throw test::Abort{};                                            \
        }                                                                   \
    } while (0)

#define CHECK_EQ(a, b)                                                                                     \
    do {                                                                                                   \
        auto&& va_ = (a);                                                                                  \
        auto&& vb_ = (b);                                                                                  \
        if (!(va_ == vb_))                                                                                 \
            test::fail(__FILE__, __LINE__, "CHECK_EQ(" #a ", " #b "): " + test::show(va_) + " vs " + test::show(vb_)); \
    } while (0)

#define CHECK_THROWS(expr)                                                         \
    do {                                                                           \
        bool threw_ = false;                                                       \
        try {                                                                      \
            (void)(expr);                                                          \
        } catch (...) {                                                            \
            threw_ = true;                                                         \
        }                                                                          \
        if (!threw_) test::fail(__FILE__, __LINE__, "CHECK_THROWS(" #expr ")");    \
    } while (0)
