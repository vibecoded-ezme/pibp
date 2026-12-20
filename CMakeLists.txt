cmake_minimum_required(VERSION 3.17)
project(pibp VERSION 0.7.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(PIBP_STATIC "Link a fully static executable where supported" OFF)
option(PIBP_NATIVE "Compile with -march=native" OFF)
option(PIBP_LTO "Enable interprocedural optimization" OFF)
option(PIBP_SANITIZE "Enable AddressSanitizer/UBSan" OFF)
option(PIBP_MIMALLOC "Use mimalloc as the process allocator" OFF)
option(PIBP_FORCE_SCALAR "Disable SIMD row filtering and unfiltering" OFF)

if(MSVC AND PIBP_STATIC)
  # Static CRT for pibp and all fetched static libraries.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(PIBP_MIMALLOC AND PIBP_SANITIZE)
  message(FATAL_ERROR "pibp: PIBP_MIMALLOC cannot be combined with sanitizers")
endif()

find_package(Threads REQUIRED)

if(PIBP_NATIVE)
  include(CheckCCompilerFlag)
  include(CheckCXXCompilerFlag)
  check_c_compiler_flag("-march=native" PIBP_HAS_MARCH_C)
  check_cxx_compiler_flag("-march=native" PIBP_HAS_MARCH_CXX)
  if(PIBP_HAS_MARCH_C)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -march=native -mtune=native")
  endif()
  if(PIBP_HAS_MARCH_CXX)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=native -mtune=native")
  endif()
endif()

if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD)
endif()
include(FetchContent)

# zlib-ng with the zlib-compatible API.  The exact revision matches pibp so
# both projects exercise the same compressor.
set(ZLIB_COMPAT ON CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(WITH_GTEST OFF CACHE BOOL "" FORCE)
set(WITH_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(ZLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(ZLIBNG_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
if(PIBP_NATIVE)
  set(WITH_NATIVE_INSTRUCTIONS ON CACHE BOOL "" FORCE)
endif()
FetchContent_Declare(zlibng
  GIT_REPOSITORY https://github.com/zlib-ng/zlib-ng.git
  GIT_TAG 12731092979c6d07f42da27da673a9f6c7b13586)
FetchContent_MakeAvailable(zlibng)

# libdeflate handles complete raw DEFLATE streams and checksums.  It cannot
# produce the sync-flushed fragments used by the independent-chunk encoder.
set(LIBDEFLATE_BUILD_STATIC_LIB ON CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libdeflate
  GIT_REPOSITORY https://github.com/ebiggers/libdeflate.git
  GIT_TAG 92e6a0db9fa848d742f9eb286c92afc60f2c3dda)
FetchContent_MakeAvailable(libdeflate)

if(PIBP_MIMALLOC)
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

add_executable(pibp
  src/main.cpp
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
  src/unfilter_parallel.cpp
  src/unfilter_scalar.cpp
  src/unfilter_x86.cpp
  src/unfilter_neon.cpp)

target_include_directories(pibp PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_BINARY_DIR}/include")
target_include_directories(pibp SYSTEM PRIVATE
  "${zlibng_BINARY_DIR}"
  "${zlibng_SOURCE_DIR}")
target_link_libraries(pibp PRIVATE Threads::Threads zlibstatic
  libdeflate_static)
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
endif()

if(PIBP_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT PIBP_IPO_SUPPORTED OUTPUT PIBP_IPO_ERROR)
  if(PIBP_IPO_SUPPORTED)
    set_target_properties(pibp PROPERTIES INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    message(STATUS "pibp: LTO not supported: ${PIBP_IPO_ERROR}")
  endif()
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(pibp PRIVATE -Wall -Wextra -Wpedantic -fstack-protector-strong -Wformat -Wformat-security)
  target_compile_definitions(pibp PRIVATE _GLIBCXX_ASSERTIONS)
  if(UNIX AND NOT APPLE AND NOT WIN32)
    target_link_options(pibp PRIVATE -Wl,-z,relro,-z,now)
  endif()
endif()

include(GNUInstallDirs)
install(TARGETS pibp RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT pibp)
install(FILES README.md LICENSE
        DESTINATION "${CMAKE_INSTALL_DOCDIR}" COMPONENT pibp OPTIONAL)
install(FILES docs/build.md docs/design.md docs/technical.md
        docs/benchmarks.md docs/benchmarks-dev.md docs/experimental-filters.md
        docs/pidb-integration.md
        DESTINATION "${CMAKE_INSTALL_DOCDIR}/docs" COMPONENT pibp OPTIONAL)
