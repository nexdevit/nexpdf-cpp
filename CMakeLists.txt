cmake_minimum_required(VERSION 3.16)
project(nexpdf_cpp LANGUAGES CXX)

# Header-only C++17 wrapper over libnexpdf_ffi. NEXPDF_ROOT is an unpacked release folder
# (nexpdf-ffi-<version>-<platform>, with lib/ and include/). NEXPDF_LIB_DIR is where the native
# library is: $NEXPDF_LIB_DIR, else NEXPDF_ROOT/lib, else ./lib, else target/release of the NexPDF
# source tree around this folder. Both can be CMake variables or environment variables.
if(NOT DEFINED NEXPDF_ROOT AND DEFINED ENV{NEXPDF_ROOT})
  set(NEXPDF_ROOT "$ENV{NEXPDF_ROOT}")
endif()
set(NEXPDF_ROOT "${NEXPDF_ROOT}" CACHE PATH "Unpacked NexPDF engine release (lib/ and include/)")
set(_nexpdf_default_lib "${CMAKE_CURRENT_SOURCE_DIR}/lib")
if(DEFINED ENV{NEXPDF_LIB_DIR})
  set(_nexpdf_default_lib "$ENV{NEXPDF_LIB_DIR}")
elseif(NEXPDF_ROOT)
  set(_nexpdf_default_lib "${NEXPDF_ROOT}/lib")
elseif(NOT EXISTS "${_nexpdf_default_lib}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release")
  set(_nexpdf_default_lib "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release")
endif()
set(NEXPDF_LIB_DIR "${_nexpdf_default_lib}" CACHE PATH "Directory holding libnexpdf_ffi")
# nexpdf.h: include/ in a standalone copy, NEXPDF_ROOT/include, crates/nexpdf-ffi/include in the source tree.
set(NEXPDF_C_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include")
if(NOT EXISTS "${NEXPDF_C_INCLUDE}/nexpdf.h" AND NEXPDF_ROOT AND EXISTS "${NEXPDF_ROOT}/include/nexpdf.h")
  set(NEXPDF_C_INCLUDE "${NEXPDF_ROOT}/include")
endif()
if(NOT EXISTS "${NEXPDF_C_INCLUDE}/nexpdf.h")
  set(NEXPDF_C_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../crates/nexpdf-ffi/include")
endif()
option(NEXPDF_STATIC "Link the static library (libnexpdf_ffi.a / nexpdf_ffi.lib)" OFF)

if(NEXPDF_STATIC)
  find_library(NEXPDF_LIBRARY NAMES libnexpdf_ffi.a nexpdf_ffi.lib PATHS "${NEXPDF_LIB_DIR}" NO_DEFAULT_PATH REQUIRED)
else()
  find_library(NEXPDF_LIBRARY NAMES nexpdf_ffi nexpdf_ffi.dll.lib PATHS "${NEXPDF_LIB_DIR}" NO_DEFAULT_PATH REQUIRED)
endif()

add_library(nexpdf INTERFACE)
add_library(nexdevit::nexpdf ALIAS nexpdf)
target_compile_features(nexpdf INTERFACE cxx_std_17)
target_include_directories(nexpdf INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${NEXPDF_C_INCLUDE}")
target_link_libraries(nexpdf INTERFACE "${NEXPDF_LIBRARY}")
if(NEXPDF_STATIC)
  if(APPLE)
    target_link_libraries(nexpdf INTERFACE "-framework Security" "-framework CoreFoundation")
  elseif(UNIX)
    target_link_libraries(nexpdf INTERFACE pthread dl m)
  elseif(WIN32)
    target_link_libraries(nexpdf INTERFACE ws2_32 userenv bcrypt ntdll advapi32 crypt32 secur32)
  endif()
endif()

# The optional sync client (include/nexpdf/sync.hpp): link nexdevit::nexpdf_sync for its threads,
# and with NEXPDF_SYNC_OPENSSL=ON for https:// / wss:// through OpenSSL (else plain http:// / ws://,
# or Sync::Options::connector with your own TLS).
option(NEXPDF_SYNC_OPENSSL "Built-in TLS for the sync client through OpenSSL" OFF)
find_package(Threads REQUIRED)
add_library(nexpdf_sync INTERFACE)
add_library(nexdevit::nexpdf_sync ALIAS nexpdf_sync)
target_link_libraries(nexpdf_sync INTERFACE nexdevit::nexpdf Threads::Threads)
if(NEXPDF_SYNC_OPENSSL)
  find_package(OpenSSL REQUIRED)
  target_compile_definitions(nexpdf_sync INTERFACE NEXPDF_SYNC_OPENSSL)
  target_link_libraries(nexpdf_sync INTERFACE OpenSSL::SSL OpenSSL::Crypto)
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(nexpdf_test tests/test_nexpdf.cpp)
  target_link_libraries(nexpdf_test PRIVATE nexdevit::nexpdf_sync)
  set_target_properties(nexpdf_test PROPERTIES BUILD_RPATH "${NEXPDF_LIB_DIR}")
  add_test(NAME nexpdf_test COMMAND nexpdf_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sample.pdf")
  add_executable(nexpdf_sync_test tests/test_sync.cpp)
  target_link_libraries(nexpdf_sync_test PRIVATE nexdevit::nexpdf_sync)
  set_target_properties(nexpdf_sync_test PROPERTIES BUILD_RPATH "${NEXPDF_LIB_DIR}")
  add_test(NAME nexpdf_sync_test COMMAND nexpdf_sync_test)
endif()
