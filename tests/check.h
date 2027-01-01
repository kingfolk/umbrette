#pragma once
// No framework: CHECK counts failures, main reports them.
#include <cstdint>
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
void testEmitter();                    // emitter_tests.cpp
void testCatalog();                    // catalog_tests.cpp
void testPlans(umb::WorkerPool& pool); // plan_tests.cpp
void testSql(umb::WorkerPool& pool);   // sql_tests.cpp
void testPrepared(umb::WorkerPool& pool); // prepared_tests.cpp
/// With the random plans [first, last). typed_plan_tests.cpp
void testTypedPlans(umb::WorkerPool& pool);
void testTypedPlans(umb::WorkerPool& pool, uint64_t first, uint64_t last);
