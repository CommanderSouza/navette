#pragma once

#include <print>

inline int failures = 0;

inline void check(bool condition, const char* what) {
  if (!condition) {
    std::println(stderr, "FAIL: {}", what);
    ++failures;
  }
}
