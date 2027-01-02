cmake_minimum_required(VERSION 3.25)
project(umbrette LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_FLAGS_RELEASE "-O2") # keep asserts; the C++ baseline is defined at -O2
set(UMBRETTE_SANITIZE "" CACHE STRING "Sanitizers to build with: address,undefined or thread")

# AsmJit is only our instruction encoder: everything above the AArch64 assembler is switched off.
include(FetchContent)
foreach(part FOREIGN BUILDER COMPILER UJIT INTROSPECTION TEXT LOGGING)
  set(ASMJIT_NO_${part} ON CACHE BOOL "" FORCE)
endforeach()
set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
FetchContent_Declare(asmjit
  GIT_REPOSITORY https://github.com/asmjit/asmjit.git
  GIT_TAG 278dfe979a2facad7de271ff152af5868dd4d395
  EXCLUDE_FROM_ALL SYSTEM)
FetchContent_MakeAvailable(asmjit)

add_library(umb STATIC
  src/sql/binder.cpp
  src/sql/cache.cpp
  src/sql/csv.cpp
  src/sql/expectation.cpp
  src/sql/expressions.cpp
  src/sql/keys.cpp
  src/sql/parameters.cpp
  src/sql/parser.cpp
  src/sql/planner.cpp
  src/sql/sql.cpp
  src/umb/catalog.cpp
  src/umb/compiled_plan.cpp
  src/umb/dense_table.cpp
  src/umb/hash_table.cpp
  src/umb/ir.cpp
  src/umb/layout.cpp
  src/umb/like.cpp
  src/umb/lower_a64.cpp
  src/umb/memory.cpp
  src/umb/plan.cpp
  src/umb/plan_text.cpp
  src/umb/result.cpp
  src/umb/row_store.cpp
  src/umb/run.cpp
  src/umb/table.cpp
  src/umb/type.cpp
  src/umb/vector_filter.cpp
  src/umb/worker_pool.cpp
  src/queries/program.cpp
  src/queries/tiny.cpp
  src/queries/q1.cpp
  src/queries/q2.cpp
  src/queries/q3.cpp
  src/queries/q4.cpp
  src/queries/q5.cpp
  src/queries/q6.cpp
  src/queries/q7.cpp
  src/queries/q8.cpp
  src/queries/q9.cpp
  src/queries/q10.cpp
  src/queries/q11.cpp
  src/queries/q12.cpp
  src/queries/q13.cpp
  src/queries/q14.cpp
  src/queries/q15.cpp
  src/queries/q16.cpp
  src/queries/q17.cpp
  src/queries/q18.cpp
  src/queries/q19.cpp
  src/queries/q20.cpp
  src/queries/q21.cpp
  src/queries/q22.cpp)
target_include_directories(umb PUBLIC src)
find_package(Threads REQUIRED)
target_link_libraries(umb PRIVATE asmjit::asmjit PUBLIC Threads::Threads)
target_compile_options(umb PUBLIC -Wall -Wextra -Werror)
if(UMBRETTE_SANITIZE)
  target_compile_options(umb PUBLIC -fsanitize=${UMBRETTE_SANITIZE} -fno-sanitize-recover=all)
  target_link_options(umb PUBLIC -fsanitize=${UMBRETTE_SANITIZE})
endif()

add_executable(umbrette tools/main.cpp)
target_link_libraries(umbrette PRIVATE umb)

enable_testing()
add_executable(umb_tests tests/tests.cpp tests/catalog_tests.cpp tests/emitter_tests.cpp tests/plan_tests.cpp tests/prepared_tests.cpp tests/sql_tests.cpp tests/typed_plan_tests.cpp)
target_link_libraries(umb_tests PRIVATE umb asmjit::asmjit)
foreach(part engine plans sql prepared typed)
  add_test(NAME ${part} COMMAND umb_tests ${part})
endforeach()
