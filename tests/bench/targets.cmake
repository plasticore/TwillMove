# DSP Stress Benchmark & RT Safety Profiler targets.
# Included automatically by root CMakeLists.txt if present.

if(NOT EMSCRIPTEN)
  add_executable(twill_dsp_bench
    tests/bench/dsp_bench.cpp
    tests/bench/RtAllocTracker.cpp
  )
  target_include_directories(twill_dsp_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/bench
  )
  target_link_libraries(twill_dsp_bench PRIVATE twill_core)
  if(TARGET twill_headless_harness)
    target_link_libraries(twill_dsp_bench PRIVATE twill_headless_harness)
    target_compile_definitions(twill_dsp_bench PRIVATE TWILL_BENCH_WITH_HEADLESS_HARNESS=1)
  endif()
  target_compile_options(twill_dsp_bench PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)
endif()
