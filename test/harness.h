#pragma once
// A deliberately small test harness. The project takes no third-party
// dependencies, so there is no gtest; this provides registration, assertions
// and a summary, which is all the suite actually uses.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

namespace stest {

struct Case {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<Case>& Registry() {
  static std::vector<Case> r;
  return r;
}

inline int& Failures() { static int f = 0; return f; }
inline std::string& Current() { static std::string c; return c; }

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) {
    Registry().push_back({name, std::move(fn)});
  }
};

inline void Fail(const char* file, int line, const std::string& what) {
  fprintf(stderr, "  FAIL %s\n    at %s:%d\n    %s\n",
          Current().c_str(), file, line, what.c_str());
  Failures()++;
  throw std::string("assertion failed");
}

inline int RunAll(const char* suite) {
  int passed = 0;
  fprintf(stderr, "== %s ==\n", suite);
  for (auto& c : Registry()) {
    Current() = c.name;
    int before = Failures();
    try {
      c.fn();
    } catch (const std::string&) {
      // assertion already reported
    } catch (const std::exception& e) {
      fprintf(stderr, "  FAIL %s\n    threw: %s\n", c.name.c_str(), e.what());
      Failures()++;
    }
    if (Failures() == before) { passed++; fprintf(stderr, "  ok   %s\n", c.name.c_str()); }
  }
  fprintf(stderr, "-- %s: %d passed, %d failed\n", suite, passed, Failures());
  return Failures() == 0 ? 0 : 1;
}

}  // namespace stest

#define TEST(name)                                                       \
  static void name();                                                    \
  static ::stest::Registrar reg_##name(#name, name);                     \
  static void name()

#define CHECK_TRUE(cond)                                                 \
  do {                                                                   \
    if (!(cond)) ::stest::Fail(__FILE__, __LINE__, "expected true: " #cond); \
  } while (0)

#define CHECK_FALSE(cond)                                                \
  do {                                                                   \
    if ((cond)) ::stest::Fail(__FILE__, __LINE__, "expected false: " #cond); \
  } while (0)

#define CHECK_EQ(a, b)                                                   \
  do {                                                                   \
    auto _a = (a); auto _b = (b);                                        \
    if (!(_a == _b)) {                                                   \
      ::stest::Fail(__FILE__, __LINE__,                                  \
                    std::string(#a " == " #b " (") + std::to_string(_a) + \
                        " vs " + std::to_string(_b) + ")");              \
    }                                                                    \
  } while (0)

#define CHECK_STREQ(a, b)                                                \
  do {                                                                   \
    std::string _a = (a); std::string _b = (b);                          \
    if (_a != _b) {                                                      \
      ::stest::Fail(__FILE__, __LINE__,                                  \
                    std::string(#a " == " #b " (\"") + _a + "\" vs \"" + _b + "\")"); \
    }                                                                    \
  } while (0)

#define CHECK_NEAR(a, b, eps)                                            \
  do {                                                                   \
    double _a = (a), _b = (b);                                           \
    if (std::fabs(_a - _b) > (eps)) {                                    \
      ::stest::Fail(__FILE__, __LINE__,                                  \
                    std::string(#a " ~= " #b " (") + std::to_string(_a) + \
                        " vs " + std::to_string(_b) + ")");              \
    }                                                                    \
  } while (0)

#define CHECK_OK(expr)                                                   \
  do {                                                                   \
    ::strata::Status _s = (expr);                                        \
    if (!_s.ok()) ::stest::Fail(__FILE__, __LINE__,                      \
                                std::string("expected ok, got ") + _s.ToString()); \
  } while (0)

#define CHECK_CODE(expr, want)                                           \
  do {                                                                   \
    ::strata::Status _s = (expr);                                        \
    if (_s.code() != (want)) {                                           \
      ::stest::Fail(__FILE__, __LINE__,                                  \
                    std::string("expected ") + ::strata::CodeName(want) + \
                        ", got " + _s.ToString());                       \
    }                                                                    \
  } while (0)

#define TEST_MAIN(suite) \
  int main() { return ::stest::RunAll(suite); }
