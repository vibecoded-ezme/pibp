# Cross-compile a static musl executable with Zig's bundled libc and libc++.
#
# Usage:
#   cmake -S . -B build-musl \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/musl-zig.cmake \
#     -DCMAKE_BUILD_TYPE=Release \
#     -DPIBP_STATIC=ON
#
# Zig must be in PATH, or set ZIG=/path/to/zig in the environment.

set(MUSL_TRIPLE "" CACHE STRING "musl target triple")
if(NOT MUSL_TRIPLE)
  if(DEFINED ENV{MUSL_TRIPLE} AND NOT "$ENV{MUSL_TRIPLE}" STREQUAL "")
    set(MUSL_TRIPLE "$ENV{MUSL_TRIPLE}")
  else()
    execute_process(COMMAND uname -m
      OUTPUT_VARIABLE _pibp_host_arch
      OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_pibp_host_arch STREQUAL "aarch64" OR _pibp_host_arch STREQUAL "arm64")
      set(MUSL_TRIPLE "aarch64-linux-musl")
    elseif(_pibp_host_arch STREQUAL "x86_64" OR _pibp_host_arch STREQUAL "amd64")
      set(MUSL_TRIPLE "x86_64-linux-musl")
    elseif(_pibp_host_arch)
      set(MUSL_TRIPLE "${_pibp_host_arch}-linux-musl")
    else()
      set(MUSL_TRIPLE "x86_64-linux-musl")
    endif()
  endif()
endif()
string(REGEX REPLACE "-.*" "" _pibp_musl_arch "${MUSL_TRIPLE}")
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR "${_pibp_musl_arch}")

set(CMAKE_C_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cc")
set(CMAKE_CXX_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cxx")

# CMake 4.5 asks the linker driver for a dependency file, which Zig's lld
# does not accept.
set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)
