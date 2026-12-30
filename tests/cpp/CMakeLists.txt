set(VICIUS_TEST_SOURCE_DIR "${PROJECT_SOURCE_DIR}/src")

add_executable(MarkdownAutolinkTests MarkdownAutolinkTests.cpp "${VICIUS_TEST_SOURCE_DIR}/md4c.c")
add_executable(SetupPayloadTests SetupPayloadTests.cpp)

foreach(test_target IN ITEMS MarkdownAutolinkTests SetupPayloadTests)
  target_include_directories(${test_target} PRIVATE "${VICIUS_TEST_SOURCE_DIR}")
  add_test(NAME ${test_target} COMMAND ${test_target})
endforeach()
