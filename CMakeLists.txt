cmake_minimum_required(VERSION 3.25...3.31)

option(VICIUS_TESTS_ONLY "Build only the portable C++ unit tests" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# We need C for md4c
project(Vicius VERSION 1.0.0 LANGUAGES C CXX)

if(NOT VICIUS_TESTS_ONLY)
  if(NOT WIN32 OR NOT MSVC)
    message(FATAL_ERROR "The updater needs a Windows SDK and an MSVC-compatible toolchain. Use -DVICIUS_TESTS_ONLY=ON for portable tests.")
  endif()

  enable_language(RC)

  set(VICIUS_CUSTOM_INCLUDES "" CACHE STRING "Additional include directories for ViciusPostCustomizeMe.h")
  option(VICIUS_SELF_UPDATER_ALLOW_LOOPBACK_HTTP "Enable loopback HTTP for self-updater E2E builds" OFF)
  option(ENABLE_HYBRID_CRT "Link the UCRT dynamically instead of matching the static MSBuild CRT" OFF)

  function(vicius_configure_windows_target target)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE WINVER=0x0A00 _WIN32_WINNT=0x0A00)
    target_compile_options(${target} PRIVATE
      "$<$<COMPILE_LANGUAGE:CXX>:/EHsc>"
      "$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8;/sdl;/guard:cf>"
    )
    target_link_options(${target} PRIVATE
      /guard:cf
      /DEPENDENTLOADFLAG:0x800
      "$<$<NOT:$<CONFIG:Debug>>:/INCREMENTAL:NO;/OPT:ICF;/OPT:REF>"
    )
    # Test the target compiler architecture, not the host or pointer size (ARM64 is also 64-bit).
    if(CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
      target_link_options(${target} PRIVATE /CETCOMPAT)
    endif()
    if(ENABLE_HYBRID_CRT)
      target_link_options(${target} PRIVATE
        "/DEFAULTLIB:ucrt$<$<CONFIG:Debug>:d>.lib"
        "/NODEFAULTLIB:libucrt$<$<CONFIG:Debug>:d>.lib"
      )
    endif()
  endfunction()

  add_subdirectory(dll)
  add_subdirectory(src)
endif()

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests/cpp)
endif()
