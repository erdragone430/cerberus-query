cmake_minimum_required(VERSION 3.28)
project(cerberus_query CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON) # __int128
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(THREADS_PREFER_PTHREAD_FLAG ON)

set(CQ_SANITIZE "" CACHE STRING "Value for -fsanitize=")
set(CQ_DEPS "release" CACHE STRING "Dependency variant in .deps/")
set(deps ${CMAKE_SOURCE_DIR}/.deps/${CQ_DEPS})
if(NOT EXISTS ${deps}/lib/libparquet.a)
  message(FATAL_ERROR "Run scripts/build_deps.sh ${CQ_DEPS} first")
endif()
list(APPEND CMAKE_PREFIX_PATH ${deps})

find_package(Threads REQUIRED)
find_package(Parquet REQUIRED CONFIG)

add_compile_options(-Wall -Wextra -Werror -march=x86-64-v3)
if(CQ_SANITIZE)
  add_compile_options(-fsanitize=${CQ_SANITIZE} -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${CQ_SANITIZE})
endif()

file(GLOB engine_sources CONFIGURE_DEPENDS src/*.cpp src/*/*.cpp)
add_library(cerberus STATIC ${engine_sources})
target_include_directories(cerberus PUBLIC include src)
target_include_directories(cerberus SYSTEM PUBLIC ${deps}/include)
target_link_libraries(cerberus PUBLIC Parquet::parquet_static ${deps}/lib/libpg_query.a Threads::Threads)

add_executable(cerberus_cli tools/cerberus.cpp)
set_target_properties(cerberus_cli PROPERTIES OUTPUT_NAME cerberus)
target_link_libraries(cerberus_cli cerberus)

add_library(duckdb SHARED IMPORTED)
set_target_properties(duckdb PROPERTIES IMPORTED_LOCATION ${deps}/lib/libduckdb.so)

add_library(reference STATIC tests/support/reference.cpp)
target_include_directories(reference PUBLIC tests)
target_link_libraries(reference PUBLIC cerberus duckdb)

add_executable(tpch_gen tools/tpch_gen.cpp)
target_link_libraries(tpch_gen reference)

add_executable(fuzz fuzz/main.cpp fuzz/case.cpp fuzz/runner.cpp)
target_link_libraries(fuzz reference)

enable_testing()
file(GLOB test_sources CONFIGURE_DEPENDS tests/*.cpp)
add_executable(unit_tests ${test_sources})
target_link_libraries(unit_tests reference)
target_compile_definitions(unit_tests PRIVATE CQ_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

add_test(NAME tpch_data COMMAND tpch_gen 0.01 ${CMAKE_SOURCE_DIR}/data/tpch-sf0.01)
set_tests_properties(tpch_data PROPERTIES FIXTURES_SETUP tpch)

add_test(NAME tpch_data_large COMMAND tpch_gen 0.3 ${CMAKE_SOURCE_DIR}/data/tpch-sf0.3)
set_tests_properties(tpch_data_large PROPERTIES FIXTURES_SETUP tpch_large)
add_test(NAME tpch_large COMMAND unit_tests "-tc=large:*")
set_tests_properties(tpch_large PROPERTIES FIXTURES_REQUIRED tpch_large)
add_test(NAME command_line COMMAND ${CMAKE_SOURCE_DIR}/tests/check_cli.sh $<TARGET_FILE:cerberus_cli> ${CMAKE_SOURCE_DIR}/data/tpch-sf0.01)
set_tests_properties(command_line PROPERTIES FIXTURES_REQUIRED tpch)
if(NOT CQ_SANITIZE) # sanitizers use a lot of memory themselves
  find_program(UV uv REQUIRED)
  add_test(NAME process_memory COMMAND ${UV} run --locked --project ${CMAKE_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests/check_rss.py
                                       $<TARGET_FILE:cerberus_cli> ${CMAKE_SOURCE_DIR}/data/tpch-sf0.3)
  set_tests_properties(process_memory PROPERTIES FIXTURES_REQUIRED tpch_large)
endif()

# One ctest entry per area, so that they run at the same time.
foreach(area memory types vector expr scan agg sql optimizer tpch)
  add_test(NAME ${area} COMMAND unit_tests "-tc=${area}:*")
  set_tests_properties(${area} PROPERTIES FIXTURES_REQUIRED tpch)
endforeach()

# These are slow, so one entry per test case.
file(STRINGS tests/test_spill.cpp spill_tests REGEX "^TEST_CASE")
foreach(name IN LISTS spill_tests)
  string(REGEX REPLACE "^TEST_CASE\\(\"([^\"]+)\".*" "\\1" name "${name}")
  string(MAKE_C_IDENTIFIER "${name}" id)
  string(REPLACE "," "\\," name "${name}") # a comma separates doctest filters
  add_test(NAME ${id} COMMAND unit_tests "-tc=${name}")
  set_tests_properties(${id} PROPERTIES FIXTURES_REQUIRED tpch)
endforeach()

# Scripts of cases that once failed in the fuzzer.
file(GLOB regressions CONFIGURE_DEPENDS tests/regressions/*.sql)
add_test(NAME regressions COMMAND fuzz --replay ${regressions})

# DuckDB fails in the first case after it lost a LIMIT. In the second it loses
# one again, which the fuzzer notices only if it turned the optimizer back on.
add_test(NAME fuzz_restores_optimizer COMMAND fuzz --replay ${CMAKE_SOURCE_DIR}/tests/duckdb_overflow_without_optimizer.sql
                                              ${CMAKE_SOURCE_DIR}/tests/regressions/duckdb_loses_limit.sql)
set_tests_properties(fuzz_restores_optimizer PROPERTIES PASS_REGULAR_EXPRESSION
                     " 0 cases skipped.* 0 failures.*DuckDB ignored a LIMIT 2 times, 1 of them without another answer to compare with")

# Seeds whose joins have billions of rows and more before a filter applies. The
# fuzzer has to notice and skip them, or the case never ends.
foreach(seed 200000340 200000535 200001098 200003311)
  add_test(NAME fuzz_skips_${seed} COMMAND fuzz --seed ${seed} --cases 1)
  set_tests_properties(fuzz_skips_${seed} PROPERTIES TIMEOUT 60 PASS_REGULAR_EXPRESSION " 1 cases skipped")
endforeach()

# A short fuzz run on fixed seeds, in parallel slices.
foreach(first 1 1001 2001 3001)
  add_test(NAME fuzz_${first} COMMAND fuzz --seed ${first} --cases 75)
endforeach()
