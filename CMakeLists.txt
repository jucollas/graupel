cmake_minimum_required(VERSION 3.20)
project(graupel LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(GRAUPEL_NATIVE "Compile with -march=native" ON)
option(GRAUPEL_WERROR "Treat warnings as errors" OFF)
set(GRAUPEL_SANITIZE "" CACHE STRING "Sanitizers: empty, 'address,undefined' or 'thread'")

find_package(Threads REQUIRED)

add_library(graupel_options INTERFACE)
target_compile_options(graupel_options INTERFACE -Wall -Wextra -Wpedantic)
if(GRAUPEL_WERROR)
  target_compile_options(graupel_options INTERFACE -Werror)
endif()
if(GRAUPEL_NATIVE)
  target_compile_options(graupel_options INTERFACE -march=native)
endif()
if(GRAUPEL_SANITIZE)
  target_compile_options(graupel_options INTERFACE -fsanitize=${GRAUPEL_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  target_link_options(graupel_options INTERFACE -fsanitize=${GRAUPEL_SANITIZE})
endif()

# Recorded in every benchmark result so that numbers can be traced to a build.
string(TOUPPER "${CMAKE_BUILD_TYPE}" GRAUPEL_BUILD_TYPE_UPPER)
set(GRAUPEL_FLAGS_STRING "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${GRAUPEL_BUILD_TYPE_UPPER}}")
if(GRAUPEL_NATIVE)
  string(APPEND GRAUPEL_FLAGS_STRING " -march=native")
endif()
if(GRAUPEL_SANITIZE)
  string(APPEND GRAUPEL_FLAGS_STRING " -fsanitize=${GRAUPEL_SANITIZE}")
endif()
string(STRIP "${GRAUPEL_FLAGS_STRING}" GRAUPEL_FLAGS_STRING)

add_library(graupel_core STATIC
  src/common/types.cpp
  src/common/thread_pool.cpp
  src/common/perf.cpp
  src/storage/csv.cpp
  src/storage/table.cpp
  src/exec/expr.cpp
  src/exec/evaluator.cpp
  src/exec/pruning.cpp
  src/exec/aggregate.cpp
  src/exec/hash_join.cpp
  src/exec/operators.cpp
  src/exec/plan.cpp
  src/exec/engine.cpp
  src/exec/result.cpp
  src/row/row_engine.cpp
  src/tpch/tpch.cpp
  src/tools/query_generator.cpp
)
target_include_directories(graupel_core PUBLIC src)
target_link_libraries(graupel_core PUBLIC graupel_options Threads::Threads)
target_compile_definitions(graupel_core PRIVATE
  GRAUPEL_COMPILER="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}"
  GRAUPEL_FLAGS="${GRAUPEL_FLAGS_STRING}"
  GRAUPEL_BUILD_TYPE="${CMAKE_BUILD_TYPE}")

add_executable(graupel
  src/tools/main.cpp
  src/tools/cmd_basic.cpp
  src/tools/cmd_bench.cpp
  src/tools/cmd_fuzz.cpp
)
target_link_libraries(graupel PRIVATE graupel_core)

include(CTest)
if(BUILD_TESTING)
  add_executable(graupel_tests
    tests/testing.cpp
    tests/reference.cpp
    tests/test_basics.cpp
    tests/test_exec.cpp
    tests/test_engine.cpp
  )
  target_link_libraries(graupel_tests PRIVATE graupel_core)
  add_test(NAME unit_tests COMMAND graupel_tests)
  set_tests_properties(unit_tests PROPERTIES TIMEOUT 1200)
endif()
