find_package(argh CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(unofficial-hash-library CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(libzip CONFIG REQUIRED)
find_package(unofficial-curlpp CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(unofficial-sodium CONFIG REQUIRED)

# The neflib vcpkg port ships separate libraries but no CMake package config.
find_path(NEFLIB_INCLUDE_DIR NAMES nefarius/neflib/MiscWinApi.hpp REQUIRED)
find_library(NEFLIB_RELEASE NAMES neflib REQUIRED
  HINTS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib")
get_filename_component(NEFLIB_PREFIX "${NEFLIB_INCLUDE_DIR}" DIRECTORY)
find_library(NEFLIB_DEBUG NAMES neflib
  PATHS "${NEFLIB_PREFIX}/debug/lib" NO_DEFAULT_PATH)
add_library(neflib UNKNOWN IMPORTED)
set_target_properties(neflib PROPERTIES
  INTERFACE_INCLUDE_DIRECTORIES "${NEFLIB_INCLUDE_DIR}"
  IMPORTED_LOCATION "${NEFLIB_RELEASE}"
)
if(NEFLIB_DEBUG)
  set_property(TARGET neflib PROPERTY IMPORTED_LOCATION_DEBUG "${NEFLIB_DEBUG}")
else()
  # CMake can fall back to the Release import for any configuration without
  # a matching location. Reject Debug before generating such a build.
  string(TOUPPER "${CMAKE_CONFIGURATION_TYPES};${CMAKE_BUILD_TYPE}" NEFLIB_CONFIGS)
  if("DEBUG" IN_LIST NEFLIB_CONFIGS)
    message(FATAL_ERROR
      "neflib Debug is not installed. Use a triplet with Debug libraries, or "
      "configure Release only (-DCMAKE_CONFIGURATION_TYPES=Release for multi-config, "
      "-DCMAKE_BUILD_TYPE=Release for single-config).")
  endif()
endif()

# Header files don't *need* to be specified, but it helps some IDEs
add_executable(
  Updater
  WIN32
  Crypto.cpp Crypto.h
  Http.cpp Http.h
  InstanceConfig.Dialogs.cpp
  InstanceConfig.Download.cpp
  InstanceConfig.Postpone.cpp
  InstanceConfig.ProductInUse.cpp
  InstanceConfig.Security.cpp
  InstanceConfig.Setup.cpp
  InstanceConfig.TaskScheduler.cpp
  InstanceConfig.Template.cpp
  InstanceConfig.Updater.cpp
  InstanceConfig.Web.cpp
  InstanceConfig.cpp
  NAuthenticode.cpp NAuthenticode.h
  RegistrationScope.h
  SingleInstance.cpp SingleInstance.h
  UpdateRelease.cpp
  imgui_md.cpp imgui_md.h
  main.cpp
  markdown.cpp
  MarkdownParserFlags.h
  md4c.c md4c.h
  models/CommonTypes.hpp
  models/DownloadLocationConfig.h
  models/InstanceConfig.hpp
  models/MergedConfig.hpp
  models/NetworkConfig.hpp
  models/ProductBusyDetection.hpp
  models/ProductDetection.hpp
  models/SharedConfig.hpp
  models/SignatureValidation.hpp
  models/UpdateConfig.hpp
  models/UpdateRelease.hpp
  models/UpdateResponse.hpp
  pch.cpp pch.h
  ui.cpp UI.h
  util.cpp
)
target_include_directories(
  Updater
  PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/models"
  "${CMAKE_CURRENT_SOURCE_DIR}/../include"
  ${VICIUS_CUSTOM_INCLUDES}
)
target_link_libraries(
  Updater
  PRIVATE
  # vcpkg
  argh
  imgui::imgui
  fmt::fmt
  libzip::zip
  unofficial::curlpp::curlpp
  unofficial::hash-library
  unofficial-sodium::sodium
  Microsoft::DirectXTK
  magic_enum::magic_enum
  nlohmann_json::nlohmann_json
  spdlog::spdlog
  neflib
  # system
  advapi32
  bcrypt
  Comctl32
  debug comsuppwd
  optimized comsuppw
  crypt32
  D3D11
  d3dcompiler
  dwmapi
  dxgi
  gdi32
  iphlpapi
  msi
  ole32
  oleaut32
  Propsys
  Rpcrt4
  runtimeobject
  secur32
  shell32
  Shlwapi
  taskschd
  user32
  uuid
  Version
  winhttp
  winmm
  wintrust
  ws2_32
)

vicius_configure_windows_target(Updater)
target_compile_definitions(Updater PRIVATE _WINDOWS "$<$<CONFIG:Debug>:_DEBUG>")
if(VICIUS_SELF_UPDATER_ALLOW_LOOPBACK_HTTP)
  target_compile_definitions(Updater PRIVATE NV_SELF_UPDATER_ALLOW_LOOPBACK_HTTP)
endif()

# Stage the original RC and DLL under ASCII names. The resource uses an
# include search path rather than embedding an absolute path in RC source.
# Recopy the wrapper when the DLL is relinked so VS recompiles the resource.
set(RC_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/vicius-resource.rc")
configure_file("vīcĭus.rc" "${RC_SCRIPT}" COPYONLY)
set(RC_DIR "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
set(RC_WRAPPER "${CMAKE_CURRENT_BINARY_DIR}/vicius-wrapper.in")
set(RC_SOURCE "${RC_DIR}/vicius.rc")
set(RC_DLL "${RC_DIR}/vicius-selfupdater-resource.dll")
file(GENERATE OUTPUT "${RC_WRAPPER}" CONTENT
  "#define SELF_UPDATER_PATH \"vicius-selfupdater-resource.dll\"\n#include \"vicius-resource.rc\"\n")
add_custom_command(
  OUTPUT "${RC_SOURCE}"
  BYPRODUCTS "${RC_DLL}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${RC_DIR}"
  COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:self-updater>" "${RC_DLL}"
  COMMAND "${CMAKE_COMMAND}" -E copy "${RC_WRAPPER}" "${RC_SOURCE}"
  DEPENDS
    self-updater
    "${RC_WRAPPER}"
    "${RC_SCRIPT}"
    "${CMAKE_CURRENT_SOURCE_DIR}/resource.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/favicon.ico"
    "${CMAKE_CURRENT_SOURCE_DIR}/fonts/Ruda-Bold.ttf"
    "${CMAKE_CURRENT_SOURCE_DIR}/fonts/Ruda-Regular.ttf"
    "${CMAKE_CURRENT_SOURCE_DIR}/fonts/forkawesome-webfont.ttf"
  VERBATIM
)
target_sources(Updater PRIVATE "${RC_SOURCE}")
target_include_directories(Updater PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}"
  "${RC_DIR}"
)
install(TARGETS Updater)