// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Minimal GTest/pw_unit_test-compatible test harness used ONLY when running
// fast standalone host clang++ checks (-DOPEN_DLIGHT_STANDALONE_TEST) without
// pulling the full Bazel Pigweed graph. Under Bazel (`pw_cc_test`), the real
// `pw_unit_test/framework.h` header is used directly.

#pragma once

#ifdef OPEN_DLIGHT_STANDALONE_TEST

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace open_dlight::test_detail {

struct TestCase {
  const char* suite;
  const char* name;
  void (*fn)();
};

inline std::vector<TestCase>& Registry() {
  static std::vector<TestCase> cases;
  return cases;
}

inline int& Failures() {
  static int count = 0;
  return count;
}

struct Registrar {
  Registrar(const char* suite, const char* name, void (*fn)()) {
    Registry().push_back(TestCase{suite, name, fn});
  }
};

}  // namespace open_dlight::test_detail

#define TEST(suite, name)                                                     \
  static void suite##_##name##_TestBody();                                    \
  static ::open_dlight::test_detail::Registrar suite##_##name##_reg(          \
      #suite, #name, &suite##_##name##_TestBody);                             \
  static void suite##_##name##_TestBody()

#define EXPECT_TRUE(expr)                                                     \
  do {                                                                        \
    if (!(expr)) {                                                            \
      std::fprintf(stderr, "%s:%d: EXPECT_TRUE(%s) failed\n", __FILE__,       \
                   __LINE__, #expr);                                          \
      ++::open_dlight::test_detail::Failures();                               \
    }                                                                         \
  } while (false)

#define EXPECT_FALSE(expr) EXPECT_TRUE(!(expr))

#define EXPECT_EQ(lhs, rhs)                                                   \
  do {                                                                        \
    const auto _lhs = (lhs);                                                  \
    const auto _rhs = (rhs);                                                  \
    if (!(_lhs == _rhs)) {                                                    \
      std::fprintf(stderr, "%s:%d: EXPECT_EQ(%s, %s) failed\n", __FILE__,     \
                   __LINE__, #lhs, #rhs);                                     \
      ++::open_dlight::test_detail::Failures();                               \
    }                                                                         \
  } while (false)

#else
#include "pw_unit_test/framework.h"
#endif
