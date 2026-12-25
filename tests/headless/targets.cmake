# Reusable headless DSP harness & test suite (zero SDL, zero hardware).
# Included from root CMakeLists.txt when present.

add_library(twill_headless_harness STATIC
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/headless/HeadlessHarness.cpp
)
target_include_directories(twill_headless_harness PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/tests/headless
)
target_link_libraries(twill_headless_harness PUBLIC twill_core)
target_compile_options(twill_headless_harness PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/headless/headless_tests.cpp")
  add_executable(twill_headless_tests
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/headless/headless_tests.cpp
  )
  target_link_libraries(twill_headless_tests PRIVATE twill_headless_harness)
  target_compile_options(twill_headless_tests PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)
  add_test(NAME twill_headless_tests COMMAND twill_headless_tests)
endif()
