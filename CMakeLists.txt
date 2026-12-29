cmake_minimum_required(VERSION 3.17)
project(pibp VERSION 0.8.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(PIBP_STATIC "Link a fully static executable where supported" OFF)
option(PIBP_NATIVE "Compile with -march=native" OFF)
option(PIBP_LTO "Enable interprocedural optimization" OFF)
option(PIBP_SANITIZE "Enable AddressSanitizer/UBSan" OFF)
option(PIBP_MIMALLOC "Use mimalloc as the process allocator" OFF)
option(PIBP_FORCE_SCALAR "Disable SIMD row filtering and unfiltering" OFF)
option(PIBP_BUILD_SHARED "Build the shared libpibp library" ON)
option(PIBP_DEFLATE_ZLIB "Enable the zlib-compatible DEFLATE provider" ON)
set(PIBP_ZLIB_PROVIDER "ZLIB_NG" CACHE STRING
  "zlib API implementation: ZLIB_NG (zlib-ng compatibility API), ZLIB (FetchContent upstream zlib), ZLIB_SYSTEM (system zlib)")
set_property(CACHE PIBP_ZLIB_PROVIDER PROPERTY STRINGS
  ZLIB_NG ZLIB ZLIB_SYSTEM)
option(PIBP_DEFLATE_LIBDEFLATE "Enable the libdeflate DEFLATE provider" ON)
option(PIBP_DEFLATE_ISAL "Enable the optional ISA-L DEFLATE provider" OFF)
option(PIBP_BACKEND_ONLY "Build only the private DEFLATE backend layer and tests" OFF)
option(PIBP_TEST_HOOKS "Enable private test-only failure injection hooks" OFF)

if(MSVC AND PIBP_STATIC)
  # Static CRT for pibp and all fetched static libraries.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(PIBP_MIMALLOC AND PIBP_SANITIZE)
  message(FATAL_ERROR "pibp: PIBP_MIMALLOC cannot be combined with sanitizers")
endif()
if(PIBP_STATIC AND PIBP_SANITIZE)
  message(FATAL_ERROR "pibp: PIBP_STATIC cannot be combined with sanitizers")
endif()

find_package(Threads REQUIRED)

function(pibp_apply_sanitizers target)
  if(PIBP_SANITIZE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${target} PRIVATE
      -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endif()
endfunction()

if(PIBP_NATIVE)
  include(CheckCCompilerFlag)
  include(CheckCXXCompilerFlag)
  check_c_compiler_flag("-march=native" PIBP_HAS_MARCH_C)
  check_cxx_compiler_flag("-march=native" PIBP_HAS_MARCH_CXX)
  check_c_compiler_flag("-mtune=native" PIBP_HAS_MTUNE_C)
  check_cxx_compiler_flag("-mtune=native" PIBP_HAS_MTUNE_CXX)
  if(PIBP_HAS_MARCH_C)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -march=native")
  endif()
  if(PIBP_HAS_MTUNE_C)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -mtune=native")
  endif()
  if(PIBP_HAS_MARCH_CXX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native")
  endif()
  if(PIBP_HAS_MTUNE_CXX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mtune=native")
  endif()
endif()

if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD)
endif()
include(FetchContent)

# Dependency options are forced into the cache only while configuring each
# fetched dependency, then restored so add_subdirectory(pibp) consumers do not
# have their BUILD_SHARED_LIBS/BUILD_TESTING or dependency settings mutated.
function(pibp_cache_save_list)
  foreach(variable IN LISTS ARGN)
    if(DEFINED CACHE{${variable}})
      get_property(_pibp_type CACHE ${variable} PROPERTY TYPE)
      get_property(_pibp_value CACHE ${variable} PROPERTY VALUE)
      set(PIBP_CACHE_SAVED_${variable}_SET TRUE PARENT_SCOPE)
      set(PIBP_CACHE_SAVED_${variable}_TYPE "${_pibp_type}" PARENT_SCOPE)
      set(PIBP_CACHE_SAVED_${variable}_VALUE "${_pibp_value}" PARENT_SCOPE)
    else()
      set(PIBP_CACHE_SAVED_${variable}_SET FALSE PARENT_SCOPE)
    endif()
  endforeach()
endfunction()

function(pibp_cache_restore_list)
  foreach(variable IN LISTS ARGN)
    if(PIBP_CACHE_SAVED_${variable}_SET)
      set(${variable} "${PIBP_CACHE_SAVED_${variable}_VALUE}"
        CACHE ${PIBP_CACHE_SAVED_${variable}_TYPE} "" FORCE)
    else()
      unset(${variable} CACHE)
    endif()
  endforeach()
endfunction()

function(pibp_fetch_isal)
  # ISA-L has unconditional install() rules with no option to disable them.
  # Setting this in the function scope suppresses only ISA-L's install rules
  # (the child directory inherits the setting).
  set(CMAKE_SKIP_INSTALL_RULES TRUE)
  FetchContent_MakeAvailable(isal)
  # Keep the parent install script's include target valid while leaving no
  # ISA-L install rules (also replaces a stale script from older builds).
  if(DEFINED isal_BINARY_DIR)
    file(WRITE "${isal_BINARY_DIR}/cmake_install.cmake"
      "# ISA-L install rules are disabled by pibp.\n")
  endif()
endfunction()

if(NOT PIBP_DEFLATE_ZLIB AND NOT PIBP_DEFLATE_LIBDEFLATE
   AND NOT PIBP_DEFLATE_ISAL)
  message(FATAL_ERROR
    "pibp: at least one of PIBP_DEFLATE_ZLIB, PIBP_DEFLATE_LIBDEFLATE, "
    "or PIBP_DEFLATE_ISAL must be enabled")
endif()
if(NOT PIBP_BACKEND_ONLY AND NOT PIBP_DEFLATE_ZLIB
   AND NOT PIBP_DEFLATE_ISAL)
  message(FATAL_ERROR
    "pibp: the PNG/APNG implementation requires streaming DEFLATE "
    "compression and decompression; enable PIBP_DEFLATE_ZLIB or "
    "PIBP_DEFLATE_ISAL, or use -DPIBP_BACKEND_ONLY=ON for provider-only "
    "backend builds")
endif()

if(PIBP_DEFLATE_ZLIB)
  if(PIBP_ZLIB_PROVIDER STREQUAL "ZLIB_NG_NATIVE")
    message(FATAL_ERROR
      "pibp: zlib-ng native API is not supported by the current zlib "
      "adapter; use -DPIBP_ZLIB_PROVIDER=ZLIB_NG for zlib-ng's "
      "zlib-compatible API")
  elseif(NOT PIBP_ZLIB_PROVIDER MATCHES "^(ZLIB_NG|ZLIB|ZLIB_SYSTEM)$")
    message(FATAL_ERROR
      "pibp: unknown PIBP_ZLIB_PROVIDER='${PIBP_ZLIB_PROVIDER}'; "
      "expected ZLIB_NG, ZLIB, or ZLIB_SYSTEM")
  endif()

  add_library(pibp_zlib_dependency INTERFACE)
  if(PIBP_ZLIB_PROVIDER STREQUAL "ZLIB_NG")
    # zlib-ng with the zlib-compatible API.  The exact revision matches pibp
    # so both projects exercise the same compressor.
    pibp_cache_save_list(
      ZLIB_COMPAT BUILD_SHARED_LIBS BUILD_TESTING WITH_GTEST
      WITH_BENCHMARKS ZLIB_ENABLE_TESTS ZLIBNG_ENABLE_TESTS SKIP_INSTALL_ALL
      WITH_CRC32_CHORBA WITH_NATIVE_INSTRUCTIONS)
    set(ZLIB_COMPAT ON CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(WITH_GTEST OFF CACHE BOOL "" FORCE)
    set(WITH_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(ZLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(ZLIBNG_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    # Chorba's large-buffer CRC32 path uses a 128 KiB stack buffer, which
    # overflows musl's default 128 KiB thread stacks when checksums are called
    # from a worker/caller thread.  Use zlib-ng's other CRC32 paths instead.
    set(WITH_CRC32_CHORBA OFF CACHE BOOL "" FORCE)
    if(PIBP_NATIVE)
      set(WITH_NATIVE_INSTRUCTIONS ON CACHE BOOL "" FORCE)
    endif()
    FetchContent_Declare(zlibng
      GIT_REPOSITORY https://github.com/zlib-ng/zlib-ng.git
      GIT_TAG 12731092979c6d07f42da27da673a9f6c7b13586)
    FetchContent_MakeAvailable(zlibng)
    pibp_cache_restore_list(
      ZLIB_COMPAT BUILD_SHARED_LIBS BUILD_TESTING WITH_GTEST
      WITH_BENCHMARKS ZLIB_ENABLE_TESTS ZLIBNG_ENABLE_TESTS SKIP_INSTALL_ALL
      WITH_CRC32_CHORBA WITH_NATIVE_INSTRUCTIONS)
    # zlib-ng creates zlibstatic as an alias in single-config static builds;
    # refer to the real zlib-ng target so properties can be set on it.
    set(PIBP_SELECTED_ZLIB_TARGET zlib-ng)
    set_target_properties(${PIBP_SELECTED_ZLIB_TARGET} PROPERTIES
      POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(pibp_zlib_dependency INTERFACE
      ${PIBP_SELECTED_ZLIB_TARGET})
    target_include_directories(pibp_zlib_dependency SYSTEM INTERFACE
      "${zlibng_BINARY_DIR}"
      "${zlibng_SOURCE_DIR}")
  elseif(PIBP_ZLIB_PROVIDER STREQUAL "ZLIB")
    # Upstream zlib via FetchContent (pinned to release 1.4).
    pibp_cache_save_list(
      BUILD_SHARED_LIBS BUILD_TESTING ZLIB_BUILD_TESTING ZLIB_BUILD_SHARED
      ZLIB_BUILD_STATIC ZLIB_BUILD_EXAMPLES ZLIB_BUILD_MINIZIP ZLIB_INSTALL)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ZLIB_BUILD_MINIZIP OFF CACHE BOOL "" FORCE)
    set(ZLIB_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(zlib
      GIT_REPOSITORY https://github.com/madler/zlib.git
      GIT_TAG 99623ef7097352da7993ba614161fd6a311e046e6)
    FetchContent_MakeAvailable(zlib)
    pibp_cache_restore_list(
      BUILD_SHARED_LIBS BUILD_TESTING ZLIB_BUILD_TESTING ZLIB_BUILD_SHARED
      ZLIB_BUILD_STATIC ZLIB_BUILD_EXAMPLES ZLIB_BUILD_MINIZIP ZLIB_INSTALL)
    if(TARGET zlibstatic)
      set(PIBP_SELECTED_ZLIB_TARGET zlibstatic)
    elseif(TARGET zlib)
      set(PIBP_SELECTED_ZLIB_TARGET zlib)
    else()
      message(FATAL_ERROR
        "pibp: upstream zlib was fetched but no static zlib target was created")
    endif()
    set_target_properties(${PIBP_SELECTED_ZLIB_TARGET} PROPERTIES
      POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(pibp_zlib_dependency INTERFACE
      ${PIBP_SELECTED_ZLIB_TARGET})
    if(DEFINED zlib_SOURCE_DIR)
      target_include_directories(pibp_zlib_dependency SYSTEM INTERFACE
        "${zlib_SOURCE_DIR}"
        "${zlib_BINARY_DIR}")
    endif()
  else()
    # System-installed upstream zlib.
    find_package(ZLIB REQUIRED)
    if(TARGET ZLIB::ZLIB)
      target_link_libraries(pibp_zlib_dependency INTERFACE ZLIB::ZLIB)
    else()
      target_link_libraries(pibp_zlib_dependency INTERFACE ${ZLIB_LIBRARIES})
      target_include_directories(pibp_zlib_dependency SYSTEM INTERFACE
        ${ZLIB_INCLUDE_DIRS})
    endif()
    message(STATUS "pibp: using system zlib ${ZLIB_VERSION_STRING}")
  endif()
endif()

if(PIBP_DEFLATE_LIBDEFLATE)
  # libdeflate handles complete raw DEFLATE streams and checksums.  It cannot
  # produce the sync-flushed fragments used by the independent-chunk encoder.
  pibp_cache_save_list(
    LIBDEFLATE_BUILD_STATIC_LIB LIBDEFLATE_BUILD_SHARED_LIB
    LIBDEFLATE_BUILD_GZIP LIBDEFLATE_BUILD_TESTS LIBDEFLATE_INSTALL)
  set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
  set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
  set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
  set(LIBDEFLATE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(LIBDEFLATE_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(libdeflate
    GIT_REPOSITORY https://github.com/ebiggers/libdeflate.git
    GIT_TAG 92e6a0db9fa848d742f9eb286c92afc60f2c3dda)
  FetchContent_MakeAvailable(libdeflate)
  pibp_cache_restore_list(
    LIBDEFLATE_BUILD_STATIC_LIB LIBDEFLATE_BUILD_SHARED_LIB
    LIBDEFLATE_BUILD_GZIP LIBDEFLATE_BUILD_TESTS LIBDEFLATE_INSTALL)
  set_target_properties(libdeflate_static PROPERTIES
    POSITION_INDEPENDENT_CODE ON)
endif()

if(PIBP_DEFLATE_ISAL)
  if(NOT CMAKE_SYSTEM_PROCESSOR
     MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64|riscv64|ppc64le)$")
    message(FATAL_ERROR
      "pibp: the ISA-L provider is not supported on ${CMAKE_SYSTEM_PROCESSOR}")
  endif()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
    find_program(PIBP_NASM nasm)
    if(NOT PIBP_NASM)
      message(FATAL_ERROR
        "pibp: NASM is required for the ISA-L provider on x86-64")
    endif()
  endif()
  pibp_cache_save_list(
    ISAL_BUILD_TESTS ISAL_BUILD_PERF_TESTS ISAL_BUILD_FUZZ_TESTS
    ISAL_BUILD_ISAL_SHIM ISAL_BUILD_IGZIP_CLI ISAL_BUILD_SHARED_LIBS
    BUILD_SHARED_LIBS)
  set(ISAL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(ISAL_BUILD_PERF_TESTS OFF CACHE BOOL "" FORCE)
  set(ISAL_BUILD_FUZZ_TESTS OFF CACHE BOOL "" FORCE)
  set(ISAL_BUILD_ISAL_SHIM OFF CACHE BOOL "" FORCE)
  set(ISAL_BUILD_IGZIP_CLI OFF CACHE BOOL "" FORCE)
  set(ISAL_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(isal
    GIT_REPOSITORY https://github.com/intel/isa-l.git
    GIT_TAG 7c3479e0a9dac17f448603ec1ad64c7c625f530c)
  pibp_fetch_isal()
  pibp_cache_restore_list(
    ISAL_BUILD_TESTS ISAL_BUILD_PERF_TESTS ISAL_BUILD_FUZZ_TESTS
    ISAL_BUILD_ISAL_SHIM ISAL_BUILD_IGZIP_CLI ISAL_BUILD_SHARED_LIBS
    BUILD_SHARED_LIBS)
  set_target_properties(isal PROPERTIES POSITION_INDEPENDENT_CODE ON)
  # ISA-L's public headers contain anonymous structs that trip -Wpedantic;
  # treat the dependency include directory as a system include.
  get_target_property(PIBP_ISAL_INCLUDE_DIRS isal INTERFACE_INCLUDE_DIRECTORIES)
  if(PIBP_ISAL_INCLUDE_DIRS)
    set_target_properties(isal PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "")
    target_include_directories(isal SYSTEM INTERFACE ${PIBP_ISAL_INCLUDE_DIRS})
  endif()
endif()

if(PIBP_MIMALLOC AND NOT PIBP_BACKEND_ONLY)
  pibp_cache_save_list(
    MI_BUILD_SHARED MI_BUILD_STATIC MI_BUILD_OBJECT MI_BUILD_TESTS
    MI_BUILD_TOOLS MI_OVERRIDE MI_OVERRIDE_CXX MI_OPT_ARCH)
  set(MI_BUILD_SHARED OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_STATIC ON CACHE BOOL "" FORCE)
  set(MI_BUILD_OBJECT OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(MI_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
  set(MI_OVERRIDE ON CACHE BOOL "" FORCE)
  set(MI_OVERRIDE_CXX ON CACHE BOOL "" FORCE)
  if(PIBP_NATIVE)
    set(MI_OPT_ARCH "OFF" CACHE STRING "" FORCE)
  endif()
  FetchContent_Declare(mimalloc
    GIT_REPOSITORY https://github.com/microsoft/mimalloc.git
    GIT_TAG a959ed113802407dfc01bc6a53a5a60fc6ec6f54)
  FetchContent_MakeAvailable(mimalloc)
  pibp_cache_restore_list(
    MI_BUILD_SHARED MI_BUILD_STATIC MI_BUILD_OBJECT MI_BUILD_TESTS
    MI_BUILD_TOOLS MI_OVERRIDE MI_OVERRIDE_CXX MI_OPT_ARCH)
  if(TARGET mimalloc-static)
    set_target_properties(mimalloc-static PROPERTIES
      POSITION_INDEPENDENT_CODE ON)
  endif()
  # The override aliases differ only by a const qualifier, which trips clang's
  # -Wattribute-alias.  Suppress it for this third-party target only.  Zig's
  # clang driver does not know this option.
  if(CMAKE_C_COMPILER_ID MATCHES "Clang"
     AND NOT CMAKE_C_COMPILER MATCHES "zig"
     AND TARGET mimalloc-static)
    target_compile_options(mimalloc-static PRIVATE -Wno-attribute-alias)
  endif()
endif()

configure_file(config/pibp_version.h.in
               "${CMAKE_CURRENT_BINARY_DIR}/include/pibp_version.h" @ONLY)

# ---------------------------------------------------------------------------
# Private generic DEFLATE backend layer (not installed as public headers).
# ---------------------------------------------------------------------------

set(PIBP_DEFLATE_PROVIDER_DECLARATIONS "")
set(PIBP_DEFLATE_PROVIDER_REGISTRATIONS "")
set(PIBP_DEFLATE_BACKEND_SOURCES
  src/allocator.cpp
  src/deflate_backend.cpp
  src/deflate_checksum.cpp
  src/deflate_ops.cpp)
if(PIBP_DEFLATE_LIBDEFLATE)
  list(APPEND PIBP_DEFLATE_BACKEND_SOURCES src/deflate_libdeflate.cpp)
  string(APPEND PIBP_DEFLATE_PROVIDER_DECLARATIONS
    "namespace pibp::deflate::providers { extern const provider_descriptor libdeflate; }\n")
  string(APPEND PIBP_DEFLATE_PROVIDER_REGISTRATIONS
    "    (void)register_provider(&providers::libdeflate, 100);\n")
endif()
if(PIBP_DEFLATE_ISAL)
  list(APPEND PIBP_DEFLATE_BACKEND_SOURCES src/deflate_isal.cpp)
  string(APPEND PIBP_DEFLATE_PROVIDER_DECLARATIONS
    "namespace pibp::deflate::providers { extern const provider_descriptor isal; }\n")
  string(APPEND PIBP_DEFLATE_PROVIDER_REGISTRATIONS
    "    (void)register_provider(&providers::isal, 75);\n")
endif()
if(PIBP_DEFLATE_ZLIB)
  list(APPEND PIBP_DEFLATE_BACKEND_SOURCES src/deflate_zlib.cpp)
  string(APPEND PIBP_DEFLATE_PROVIDER_DECLARATIONS
    "namespace pibp::deflate::providers { extern const provider_descriptor zlib; }\n")
  string(APPEND PIBP_DEFLATE_PROVIDER_REGISTRATIONS
    "    (void)register_provider(&providers::zlib, 50);\n")
endif()
string(APPEND PIBP_DEFLATE_PROVIDER_DECLARATIONS
  "namespace pibp::deflate::providers { extern const provider_descriptor checksum_fallback; }\n")
string(APPEND PIBP_DEFLATE_PROVIDER_REGISTRATIONS
  "    (void)register_provider(&providers::checksum_fallback, 10);\n")

set(PIBP_DEFLATE_REGISTRATION_SOURCE
  "${CMAKE_CURRENT_BINARY_DIR}/pibp_deflate_registration.cpp")
configure_file(config/pibp_deflate_registration.cpp.in
               "${PIBP_DEFLATE_REGISTRATION_SOURCE}" @ONLY)
list(APPEND PIBP_DEFLATE_BACKEND_SOURCES "${PIBP_DEFLATE_REGISTRATION_SOURCE}")

function(pibp_configure_deflate_backend target output_name)
  set_target_properties(${target} PROPERTIES
    OUTPUT_NAME ${output_name}
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)
  target_include_directories(${target} PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_BINARY_DIR}/include")
  if(PIBP_DEFLATE_ZLIB)
    target_link_libraries(${target} PRIVATE pibp_zlib_dependency)
  endif()
  if(PIBP_DEFLATE_LIBDEFLATE)
    target_link_libraries(${target} PRIVATE libdeflate_static)
  endif()
  if(PIBP_DEFLATE_ISAL)
    target_link_libraries(${target} PRIVATE isal)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic -fstack-protector-strong
      -Wformat -Wformat-security)
    target_compile_definitions(${target} PRIVATE
      _GLIBCXX_ASSERTIONS)
  endif()
  pibp_apply_sanitizers(${target})
endfunction()

# Production backend library: no test-only registry reset hook.
add_library(pibp_deflate_backend STATIC ${PIBP_DEFLATE_BACKEND_SOURCES})
pibp_configure_deflate_backend(pibp_deflate_backend pibp_deflate_backend)

# Test-only copy of the backend with the private registry reset hook enabled.
add_library(pibp_deflate_backend_testlib STATIC EXCLUDE_FROM_ALL
  ${PIBP_DEFLATE_BACKEND_SOURCES})
pibp_configure_deflate_backend(
  pibp_deflate_backend_testlib pibp_deflate_backend_testlib)
target_compile_definitions(pibp_deflate_backend_testlib PRIVATE
  PIBP_DEFLATE_TEST_HOOKS=1)

add_executable(pibp_deflate_backend_test EXCLUDE_FROM_ALL
  tests/deflate_backend_test.cpp)
target_compile_definitions(pibp_deflate_backend_test PRIVATE
  PIBP_DEFLATE_TEST_HOOKS=1)
target_link_libraries(pibp_deflate_backend_test PRIVATE
  pibp_deflate_backend_testlib Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pibp_deflate_backend_test PRIVATE
    -Wall -Wextra -Wpedantic -Wformat -Wformat-security)
endif()
pibp_apply_sanitizers(pibp_deflate_backend_test)

if(PIBP_BACKEND_ONLY)
  return()
endif()

set(PIBP_LIBRARY_SOURCES
  src/pibp.c
  src/pibp_read.cpp
  src/pibp_write.cpp
  src/common.cpp
  src/codec.cpp
  src/filter.cpp
  src/filter_neon.cpp
  src/filter_scalar.cpp
  src/filter_x86.cpp
  src/pidb_impl.cpp
  src/png_read.cpp
  src/png_write.cpp
  src/unfilter.cpp
  src/unfilter_neon.cpp
  src/unfilter_parallel.cpp
  src/unfilter_scalar.cpp
  src/unfilter_x86.cpp
  ${PIBP_DEFLATE_BACKEND_SOURCES})

add_library(pibp_static STATIC ${PIBP_LIBRARY_SOURCES})
set_target_properties(pibp_static PROPERTIES
  OUTPUT_NAME pibp
  C_STANDARD 99
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF)
target_include_directories(pibp_static PUBLIC
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>"
  "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_include_directories(pibp_static PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_BINARY_DIR}/include")
target_link_libraries(pibp_static PUBLIC Threads::Threads)
# The library's own backend translation units need provider headers while
# compiling; keep these links build-tree-only so the installed static target
# continues to reference the private package helpers declared below.
if(PIBP_DEFLATE_ZLIB)
  target_link_libraries(pibp_static PRIVATE
    "$<BUILD_INTERFACE:pibp_zlib_dependency>")
endif()
if(PIBP_DEFLATE_LIBDEFLATE)
  target_link_libraries(pibp_static PRIVATE
    "$<BUILD_INTERFACE:libdeflate_static>")
endif()
if(PIBP_DEFLATE_ISAL)
  target_link_libraries(pibp_static PRIVATE
    "$<BUILD_INTERFACE:isal>")
endif()
if(PIBP_DEFLATE_ZLIB)
  if(PIBP_ZLIB_PROVIDER STREQUAL "ZLIB_SYSTEM")
    target_link_libraries(pibp_static INTERFACE
      "$<BUILD_INTERFACE:pibp_zlib_dependency>"
      "$<INSTALL_INTERFACE:ZLIB::ZLIB>")
  else()
    target_link_libraries(pibp_static INTERFACE
      "$<BUILD_INTERFACE:pibp_zlib_dependency>"
      "$<INSTALL_INTERFACE:pibp_private_zlib>")
  endif()
endif()
if(PIBP_DEFLATE_LIBDEFLATE)
  target_link_libraries(pibp_static INTERFACE
    "$<BUILD_INTERFACE:libdeflate_static>"
    "$<INSTALL_INTERFACE:pibp_private_libdeflate>")
endif()
if(PIBP_DEFLATE_ISAL)
  target_link_libraries(pibp_static INTERFACE
    "$<BUILD_INTERFACE:isal>"
    "$<INSTALL_INTERFACE:pibp_private_isal>")
endif()
if(UNIX AND NOT APPLE)
  target_link_libraries(pibp_static PUBLIC m)
endif()
if(PIBP_FORCE_SCALAR)
  target_compile_definitions(pibp_static PRIVATE PIBP_FORCE_SCALAR=1)
endif()
if(PIBP_TEST_HOOKS)
  target_compile_definitions(pibp_static PRIVATE PIBP_TEST_HOOKS=1)
endif()
if(NOT WIN32)
  target_compile_definitions(pibp_static PRIVATE
    _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE)
endif()

set(PIBP_LIBRARY_TARGETS pibp_static)
if(PIBP_BUILD_SHARED)
  add_library(pibp_shared SHARED ${PIBP_LIBRARY_SOURCES})
  set_target_properties(pibp_shared PROPERTIES
    OUTPUT_NAME pibp
    VERSION ${PROJECT_VERSION}
    SOVERSION 0
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF)
  if(WIN32)
    set_target_properties(pibp_shared PROPERTIES
      ARCHIVE_OUTPUT_NAME pibp_import)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_target_properties(pibp_shared PROPERTIES
      C_VISIBILITY_PRESET hidden
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN ON)
  endif()
  target_compile_definitions(pibp_shared PRIVATE PIBP_BUILD_SHARED=1)
  target_compile_definitions(pibp_shared INTERFACE PIBP_USE_SHARED)
  target_include_directories(pibp_shared PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
  target_include_directories(pibp_shared PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/include")
  target_link_libraries(pibp_shared PRIVATE Threads::Threads)
  if(PIBP_DEFLATE_ZLIB)
    target_link_libraries(pibp_shared PRIVATE pibp_zlib_dependency)
  endif()
  if(PIBP_DEFLATE_LIBDEFLATE)
    target_link_libraries(pibp_shared PRIVATE libdeflate_static)
  endif()
  if(PIBP_DEFLATE_ISAL)
    target_link_libraries(pibp_shared PRIVATE isal)
  endif()
  if(UNIX AND NOT APPLE)
    target_link_libraries(pibp_shared PRIVATE m)
  endif()
  if(PIBP_MIMALLOC)
    target_link_libraries(pibp_shared PRIVATE mimalloc-static)
    target_include_directories(pibp_shared SYSTEM PRIVATE
      "${mimalloc_SOURCE_DIR}/include")
  endif()
  if(PIBP_FORCE_SCALAR)
    target_compile_definitions(pibp_shared PRIVATE PIBP_FORCE_SCALAR=1)
  endif()
  if(NOT WIN32)
    target_compile_definitions(pibp_shared PRIVATE
      _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE)
  endif()
  list(APPEND PIBP_LIBRARY_TARGETS pibp_shared)
endif()

add_library(pibp::static ALIAS pibp_static)
if(PIBP_BUILD_SHARED)
  add_library(pibp::shared ALIAS pibp_shared)
endif()
set_target_properties(pibp_static PROPERTIES EXPORT_NAME static)
if(PIBP_BUILD_SHARED)
  set_target_properties(pibp_shared PROPERTIES EXPORT_NAME shared)
endif()

if(PIBP_TEST_HOOKS)
  add_executable(pibp_worker_failure_test
    tests/worker_failure_test.cpp)
  target_include_directories(pibp_worker_failure_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/include")
  target_compile_definitions(pibp_worker_failure_test PRIVATE
    PIBP_TEST_HOOKS=1)
  target_link_libraries(pibp_worker_failure_test PRIVATE
    pibp_static Threads::Threads)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(pibp_worker_failure_test PRIVATE
      -UNDEBUG -Wall -Wextra -Wpedantic -Wformat -Wformat-security)
  endif()
  pibp_apply_sanitizers(pibp_worker_failure_test)
endif()

# Public-API tests are built on demand by `make test-api` rather than as part
# of the default build.  Assertions stay enabled in Release test builds.
function(pibp_add_api_test target source)
  add_executable(${target} EXCLUDE_FROM_ALL ${source})
  set_target_properties(${target} PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    LINKER_LANGUAGE CXX)
  target_link_libraries(${target} PRIVATE pibp_static Threads::Threads)
  if(PIBP_DEFLATE_ZLIB)
    target_link_libraries(${target} PRIVATE pibp_zlib_dependency)
  endif()
  if(PIBP_DEFLATE_LIBDEFLATE)
    target_link_libraries(${target} PRIVATE libdeflate_static)
  endif()
  if(PIBP_DEFLATE_ISAL)
    target_link_libraries(${target} PRIVATE isal)
  endif()
  if(PIBP_MIMALLOC)
    target_link_libraries(${target} PRIVATE mimalloc-static)
    target_include_directories(${target} SYSTEM PRIVATE
      "${mimalloc_SOURCE_DIR}/include")
  endif()
  if(UNIX AND NOT APPLE)
    target_link_libraries(${target} PRIVATE m)
  endif()
  if(MSVC)
    target_compile_options(${target} PRIVATE /UNDEBUG)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${target} PRIVATE
      -UNDEBUG -Wall -Wextra -Wpedantic -Wformat -Wformat-security)
  endif()
  pibp_apply_sanitizers(${target})
endfunction()

pibp_add_api_test(pibp_api_smoke tests/api_smoke.c)
pibp_add_api_test(pibp_api_version tests/api_version.c)
pibp_add_api_test(pibp_api_decode tests/api_decode.c)
pibp_add_api_test(pibp_api_encode tests/api_encode.c)
pibp_add_api_test(pibp_api_io tests/api_io.c)
pibp_add_api_test(pibp_api_correctness tests/api_correctness.c)
pibp_add_api_test(pibp_api_callback_ex tests/api_callback_ex.c)
pibp_add_api_test(pibp_api_pibp_output tests/api_pibp_output.c)
pibp_add_api_test(pibp_api_version_cpp tests/api_version_cpp.cpp)
pibp_add_api_test(pibp_api_versioned_info tests/api_versioned_info.c)
pibp_add_api_test(pibp_api_allocator tests/api_allocator.c)
pibp_add_api_test(pibp_api_stream tests/api_stream.c)

set(PIBP_API_TEST_TARGETS
  pibp_api_smoke
  pibp_api_version
  pibp_api_decode
  pibp_api_encode
  pibp_api_io
  pibp_api_correctness
  pibp_api_callback_ex
  pibp_api_pibp_output
  pibp_api_version_cpp
  pibp_api_versioned_info
  pibp_api_allocator
  pibp_api_stream)
set(PIBP_API_TEST_WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/api-tests")
file(MAKE_DIRECTORY "${PIBP_API_TEST_WORK_DIR}")

add_custom_target(pibp_test_api
  COMMAND ${CMAKE_COMMAND} -E make_directory "${PIBP_API_TEST_WORK_DIR}"
  COMMAND ${CMAKE_COMMAND} -E echo "  api_smoke"
  COMMAND $<TARGET_FILE:pibp_api_smoke>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_version"
  COMMAND $<TARGET_FILE:pibp_api_version>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_decode"
  COMMAND $<TARGET_FILE:pibp_api_decode>
          "${PIBP_API_TEST_WORK_DIR}/decode.png"
  COMMAND ${CMAKE_COMMAND} -E echo "  api_encode"
  COMMAND $<TARGET_FILE:pibp_api_encode>
          "${PIBP_API_TEST_WORK_DIR}/encode"
  COMMAND ${CMAKE_COMMAND} -E echo "  api_io"
  COMMAND $<TARGET_FILE:pibp_api_io>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_correctness"
  COMMAND $<TARGET_FILE:pibp_api_correctness>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_callback_ex"
  COMMAND $<TARGET_FILE:pibp_api_callback_ex>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_pibp_output"
  COMMAND $<TARGET_FILE:pibp_api_pibp_output>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_version_cpp"
  COMMAND $<TARGET_FILE:pibp_api_version_cpp>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_versioned_info"
  COMMAND $<TARGET_FILE:pibp_api_versioned_info>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_allocator"
  COMMAND $<TARGET_FILE:pibp_api_allocator>
  COMMAND ${CMAKE_COMMAND} -E echo "  api_stream"
  COMMAND $<TARGET_FILE:pibp_api_stream>
  DEPENDS ${PIBP_API_TEST_TARGETS}
  WORKING_DIRECTORY "${PIBP_API_TEST_WORK_DIR}"
  COMMENT "Running API tests"
  VERBATIM)

add_executable(pibp
  src/main.cpp)

target_include_directories(pibp PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_BINARY_DIR}/include")
target_link_libraries(pibp PRIVATE pibp_static Threads::Threads)
if(WIN32 AND MINGW)
  # MinGW needs the Unicode entry point for wmain().
  target_link_options(pibp PRIVATE -municode)
endif()
if(PIBP_DEFLATE_ZLIB)
  target_link_libraries(pibp PRIVATE pibp_zlib_dependency)
endif()
if(PIBP_DEFLATE_LIBDEFLATE)
  target_link_libraries(pibp PRIVATE libdeflate_static)
endif()
if(PIBP_DEFLATE_ISAL)
  target_link_libraries(pibp PRIVATE isal)
endif()
if(PIBP_MIMALLOC)
  target_link_libraries(pibp PRIVATE mimalloc-static)
  target_include_directories(pibp SYSTEM PRIVATE "${mimalloc_SOURCE_DIR}/include")
endif()
if(UNIX AND NOT APPLE)
  target_link_libraries(pibp PRIVATE m)
endif()
target_compile_definitions(pibp PRIVATE PIBP_VERSION="${PROJECT_VERSION}")
if(PIBP_FORCE_SCALAR)
  target_compile_definitions(pibp PRIVATE PIBP_FORCE_SCALAR=1)
endif()
if(NOT WIN32)
  target_compile_definitions(pibp PRIVATE _FILE_OFFSET_BITS=64 _LARGEFILE_SOURCE)
endif()

if(PIBP_STATIC)
  if(MSVC)
    # CMAKE_MSVC_RUNTIME_LIBRARY above selects the static runtime.
  elseif(WIN32)
    target_link_options(pibp PRIVATE -static -static-libgcc -static-libstdc++)
  elseif(APPLE)
    message(WARNING "pibp: fully static executables are not supported on macOS")
  else()
    target_link_options(pibp PRIVATE -static)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      # GCC is configured with --enable-default-pie on many distributions.
      target_link_options(pibp PRIVATE -no-pie)
    endif()
    set_target_properties(pibp PROPERTIES POSITION_INDEPENDENT_CODE OFF)
  endif()
endif()

if(PIBP_SANITIZE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pibp PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(pibp PRIVATE -fsanitize=address,undefined)
  foreach(target IN LISTS PIBP_LIBRARY_TARGETS)
    target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  endforeach()
  if(PIBP_BUILD_SHARED)
    target_link_options(pibp_shared PRIVATE -fsanitize=address,undefined)
  endif()
endif()

if(PIBP_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT PIBP_IPO_SUPPORTED OUTPUT PIBP_IPO_ERROR)
  if(PIBP_IPO_SUPPORTED)
    set_target_properties(pibp PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
    foreach(target IN LISTS PIBP_LIBRARY_TARGETS)
      set_target_properties(${target} PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
    endforeach()
  else()
    message(STATUS "pibp: LTO not supported: ${PIBP_IPO_ERROR}")
  endif()
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pibp PRIVATE -Wall -Wextra -Wpedantic -fstack-protector-strong -Wformat -Wformat-security)
  target_compile_definitions(pibp PRIVATE _GLIBCXX_ASSERTIONS)
  foreach(target IN LISTS PIBP_LIBRARY_TARGETS)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -fstack-protector-strong -Wformat -Wformat-security)
    target_compile_definitions(${target} PRIVATE _GLIBCXX_ASSERTIONS)
  endforeach()
  if(UNIX AND NOT APPLE AND NOT WIN32)
    target_link_options(pibp PRIVATE -Wl,-z,relro,-z,now)
  endif()
endif()

if(PIBP_BUILD_SHARED AND UNIX AND NOT APPLE AND NOT WIN32)
  target_link_options(pibp_shared PRIVATE
    -Wl,-z,relro,-z,now -Wl,--exclude-libs,ALL
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/pibp.map")
  if(NOT PIBP_SANITIZE)
    target_link_options(pibp_shared PRIVATE -Wl,--no-undefined)
  endif()
endif()

# ---------------------------------------------------------------------------
# Installation and CMake package configuration
# ---------------------------------------------------------------------------

set(PIBP_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/pibp")
set(PIBP_PRIVATE_LIBDIR "${CMAKE_INSTALL_LIBDIR}/pibp")
set(PIBP_PRIVATE_ZLIB_FILENAME
  "${CMAKE_STATIC_LIBRARY_PREFIX}pibp-zlib${CMAKE_STATIC_LIBRARY_SUFFIX}")
set(PIBP_PRIVATE_LIBDEFLATE_FILENAME
  "${CMAKE_STATIC_LIBRARY_PREFIX}pibp-libdeflate${CMAKE_STATIC_LIBRARY_SUFFIX}")
set(PIBP_PRIVATE_ISAL_FILENAME
  "${CMAKE_STATIC_LIBRARY_PREFIX}pibp-isal${CMAKE_STATIC_LIBRARY_SUFFIX}")

if(PIBP_DEFLATE_ZLIB AND NOT PIBP_ZLIB_PROVIDER STREQUAL "ZLIB_SYSTEM")
  install(FILES "$<TARGET_FILE:${PIBP_SELECTED_ZLIB_TARGET}>"
          DESTINATION "${PIBP_PRIVATE_LIBDIR}"
          RENAME "${PIBP_PRIVATE_ZLIB_FILENAME}"
          COMPONENT pibp)
endif()
if(PIBP_DEFLATE_LIBDEFLATE)
  install(FILES "$<TARGET_FILE:libdeflate_static>"
          DESTINATION "${PIBP_PRIVATE_LIBDIR}"
          RENAME "${PIBP_PRIVATE_LIBDEFLATE_FILENAME}"
          COMPONENT pibp)
endif()
if(PIBP_DEFLATE_ISAL)
  install(FILES "$<TARGET_FILE:isal>"
          DESTINATION "${PIBP_PRIVATE_LIBDIR}"
          RENAME "${PIBP_PRIVATE_ISAL_FILENAME}"
          COMPONENT pibp)
endif()

set(PIBP_PACKAGE_DEPENDENCY_LINES "find_dependency(Threads)")
if(PIBP_DEFLATE_ZLIB AND PIBP_ZLIB_PROVIDER STREQUAL "ZLIB_SYSTEM")
  string(APPEND PIBP_PACKAGE_DEPENDENCY_LINES "\nfind_dependency(ZLIB)")
endif()
if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
  set(PIBP_PACKAGE_PRIVATE_LIBDIR "${CMAKE_INSTALL_LIBDIR}/pibp")
else()
  set(PIBP_PACKAGE_PRIVATE_LIBDIR
    "\${PACKAGE_PREFIX_DIR}/${CMAKE_INSTALL_LIBDIR}/pibp")
endif()
set(PIBP_PACKAGE_PRIVATE_TARGET_LINES "")
if(PIBP_DEFLATE_ZLIB AND NOT PIBP_ZLIB_PROVIDER STREQUAL "ZLIB_SYSTEM")
  string(APPEND PIBP_PACKAGE_PRIVATE_TARGET_LINES
    "if(NOT TARGET pibp_private_zlib)\n"
    "  add_library(pibp_private_zlib STATIC IMPORTED)\n"
    "  set_target_properties(pibp_private_zlib PROPERTIES\n"
    "    IMPORTED_LOCATION \"${PIBP_PACKAGE_PRIVATE_LIBDIR}/${PIBP_PRIVATE_ZLIB_FILENAME}\")\n"
    "endif()\n")
endif()
if(PIBP_DEFLATE_LIBDEFLATE)
  string(APPEND PIBP_PACKAGE_PRIVATE_TARGET_LINES
    "if(NOT TARGET pibp_private_libdeflate)\n"
    "  add_library(pibp_private_libdeflate STATIC IMPORTED)\n"
    "  set_target_properties(pibp_private_libdeflate PROPERTIES\n"
    "    IMPORTED_LOCATION \"${PIBP_PACKAGE_PRIVATE_LIBDIR}/${PIBP_PRIVATE_LIBDEFLATE_FILENAME}\")\n"
    "endif()\n")
endif()
if(PIBP_DEFLATE_ISAL)
  string(APPEND PIBP_PACKAGE_PRIVATE_TARGET_LINES
    "if(NOT TARGET pibp_private_isal)\n"
    "  add_library(pibp_private_isal STATIC IMPORTED)\n"
    "  set_target_properties(pibp_private_isal PROPERTIES\n"
    "    IMPORTED_LOCATION \"${PIBP_PACKAGE_PRIVATE_LIBDIR}/${PIBP_PRIVATE_ISAL_FILENAME}\")\n"
    "endif()\n")
endif()

include(CMakePackageConfigHelpers)
configure_package_config_file(
  cmake/pibpConfig.cmake.in
  "${CMAKE_CURRENT_BINARY_DIR}/pibpConfig.cmake"
  INSTALL_DESTINATION "${PIBP_INSTALL_CMAKEDIR}")
write_basic_package_version_file(
  "${CMAKE_CURRENT_BINARY_DIR}/pibpConfigVersion.cmake"
  VERSION "${PROJECT_VERSION}"
  COMPATIBILITY SameMajorVersion)

install(TARGETS pibp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT pibp)
install(FILES include/pibp.h
        "${CMAKE_CURRENT_BINARY_DIR}/include/pibp_version.h"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" COMPONENT pibp)
if(PIBP_BUILD_SHARED)
  install(TARGETS pibp_static pibp_shared
          EXPORT pibpTargets
          ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT pibp
          LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT pibp
          RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT pibp)
else()
  install(TARGETS pibp_static
          EXPORT pibpTargets
          ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT pibp)
endif()
install(EXPORT pibpTargets
        FILE pibpTargets.cmake
        NAMESPACE pibp::
        DESTINATION "${PIBP_INSTALL_CMAKEDIR}"
        COMPONENT pibp)
install(FILES
          "${CMAKE_CURRENT_BINARY_DIR}/pibpConfig.cmake"
          "${CMAKE_CURRENT_BINARY_DIR}/pibpConfigVersion.cmake"
        DESTINATION "${PIBP_INSTALL_CMAKEDIR}"
        COMPONENT pibp)
install(FILES README.md LICENSE
        DESTINATION "${CMAKE_INSTALL_DOCDIR}" COMPONENT pibp OPTIONAL)
install(FILES docs/api.md docs/build.md docs/design.md docs/technical.md
        docs/benchmarks.md docs/benchmarks-dev.md docs/experimental-filters.md
        docs/pidb-integration.md
        DESTINATION "${CMAKE_INSTALL_DOCDIR}/docs" COMPONENT pibp OPTIONAL)
