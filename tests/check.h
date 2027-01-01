#pragma once
// No framework: CHECK counts failures, main reports them.
#include <print>
#include <source_location>
#include <string>

inline int failures = 0;
inline void check(bool ok, const std::string& what, std::source_location at = std::source_location::current()) {
  if (ok) return;
  ++failures;
  std::println(stderr, "{}:{}: FAILED {}", at.file_name(), at.line(), what);
}

template <class E, class F>
void checkThrows(F&& f, const std::string& what, std::source_location at = std::source_location::current()) {
  try {
    f();
  } catch (const E&) {
    return;
  }
  check(false, what + " did not throw", at);
}

namespace umb {
class WorkerPool;
}
void testPlans(umb::WorkerPool& pool); // plan_tests.cpp
