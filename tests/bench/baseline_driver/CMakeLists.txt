cmake_minimum_required(VERSION 3.20)
project(TwillMoveDspBenchBaseline LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(TWILL_BASELINE_SRC "" CACHE PATH "Path to read-only baseline TwillMove worktree")
if(NOT TWILL_BASELINE_SRC OR NOT EXISTS "${TWILL_BASELINE_SRC}/CMakeLists.txt")
  message(FATAL_ERROR "Set -DTWILL_BASELINE_SRC=<path-to-baseline-worktree>")
endif()

add_subdirectory("${TWILL_BASELINE_SRC}" "${CMAKE_BINARY_DIR}/twill_baseline" EXCLUDE_FROM_ALL)

set(HEADLESS_DIR "${CMAKE_CURRENT_LIST_DIR}/../../headless")
add_library(twill_headless_harness STATIC
  "${HEADLESS_DIR}/HeadlessHarness.cpp"
)
target_include_directories(twill_headless_harness PUBLIC "${HEADLESS_DIR}")
target_link_libraries(twill_headless_harness PUBLIC twill_core)
target_compile_options(twill_headless_harness PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)

add_executable(twill_dsp_bench
  "${CMAKE_CURRENT_LIST_DIR}/../dsp_bench.cpp"
  "${CMAKE_CURRENT_LIST_DIR}/../RtAllocTracker.cpp"
)
target_include_directories(twill_dsp_bench PRIVATE
  "${CMAKE_CURRENT_LIST_DIR}/.."
)
target_link_libraries(twill_dsp_bench PRIVATE twill_headless_harness twill_core)
target_compile_definitions(twill_dsp_bench PRIVATE TWILL_BENCH_WITH_HEADLESS_HARNESS=1)
target_compile_options(twill_dsp_bench PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)
