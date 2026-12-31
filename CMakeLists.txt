cmake_minimum_required(VERSION 3.25)
project(umbrette LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_FLAGS_RELEASE "-O2") # keep asserts; the C++ baseline is defined at -O2
option(UMBRETTE_SANITIZE "Build with ASan and UBSan" OFF)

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
  src/umb/hash_table.cpp
  src/umb/ir.cpp
  src/umb/lower_a64.cpp
  src/umb/run.cpp
  src/umb/table.cpp
  src/umb/vector_filter.cpp
  src/queries/q1.cpp
  src/queries/q3.cpp
  src/queries/q6.cpp)
target_include_directories(umb PUBLIC src)
target_link_libraries(umb PRIVATE asmjit::asmjit)
target_compile_options(umb PUBLIC -Wall -Wextra -Werror)
if(UMBRETTE_SANITIZE)
  target_compile_options(umb PUBLIC -fsanitize=address,undefined -fno-sanitize-recover=all)
  target_link_options(umb PUBLIC -fsanitize=address,undefined)
endif()

add_executable(umbrette tools/main.cpp)
target_link_libraries(umbrette PRIVATE umb)

enable_testing()
add_executable(umb_tests tests/tests.cpp)
target_link_libraries(umb_tests PRIVATE umb)
add_test(NAME unit COMMAND umb_tests)
