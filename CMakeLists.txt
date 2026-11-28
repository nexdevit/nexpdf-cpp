cmake_minimum_required(VERSION 3.16)
project(nexpdf_cpp LANGUAGES CXX)

# Header-only C++17 wrapper over libnexpdf_ffi. NEXPDF_LIB_DIR is where the native library is:
# $NEXPDF_LIB_DIR, else ./lib, else target/release of the NexPDF source tree around this folder.
set(_nexpdf_default_lib "${CMAKE_CURRENT_SOURCE_DIR}/lib")
if(DEFINED ENV{NEXPDF_LIB_DIR})
  set(_nexpdf_default_lib "$ENV{NEXPDF_LIB_DIR}")
elseif(NOT EXISTS "${_nexpdf_default_lib}" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release")
  set(_nexpdf_default_lib "${CMAKE_CURRENT_SOURCE_DIR}/../../target/release")
endif()
set(NEXPDF_LIB_DIR "${_nexpdf_default_lib}" CACHE PATH "Directory holding libnexpdf_ffi")
# nexpdf.h: include/ in a standalone copy, crates/nexpdf-ffi/include in the source tree.
set(NEXPDF_C_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/include")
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

include(CTest)
if(BUILD_TESTING)
  add_executable(nexpdf_test tests/test_nexpdf.cpp)
  target_link_libraries(nexpdf_test PRIVATE nexdevit::nexpdf)
  set_target_properties(nexpdf_test PROPERTIES BUILD_RPATH "${NEXPDF_LIB_DIR}")
  add_test(NAME nexpdf_test COMMAND nexpdf_test "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/sample.pdf")
endif()
