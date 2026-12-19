# Cross-compile a static musl executable with clang.
#
# This is an alternative to musl-zig.cmake for environments where a musl C++
# cross sysroot is available but Zig is not.  The compiler is clang; the
# sysroot supplies musl and a C++ runtime (the C++ runtime in the musl.cc
# toolchains is GCC's libstdc++).
#
# Usage:
#   MUSL_CROSS=/path/to/x86_64-linux-musl-cross \
#   cmake -S . -B build-musl-clang \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/clang-musl.cmake \
#     -DCMAKE_BUILD_TYPE=Release \
#     -DPIBP_STATIC=ON
#
# The toolchain root is read from the MUSL_CROSS cache variable or the
# environment.  CMake re-includes this file in try_compile projects, where the
# cache variable is not propagated, hence the environment fallback.

set(MUSL_TRIPLE "" CACHE STRING "musl target triple")
set(MUSL_CROSS "" CACHE PATH "musl C++ cross toolchain root")
if(NOT MUSL_TRIPLE)
  if(DEFINED ENV{MUSL_TRIPLE} AND NOT "$ENV{MUSL_TRIPLE}" STREQUAL "")
    set(MUSL_TRIPLE "$ENV{MUSL_TRIPLE}")
  else()
    set(MUSL_TRIPLE "x86_64-linux-musl")
  endif()
endif()
if(NOT MUSL_CROSS)
  set(MUSL_CROSS "$ENV{MUSL_CROSS}")
endif()
if(NOT MUSL_CROSS)
  message(FATAL_ERROR "clang-musl.cmake: set MUSL_CROSS to a musl C++ toolchain root")
endif()

string(REGEX REPLACE "-.*" "" _pibp_musl_arch "${MUSL_TRIPLE}")
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR "${_pibp_musl_arch}")

set(_pibp_clang "$ENV{CLANG}")
set(_pibp_clangxx "$ENV{CLANGXX}")
if(NOT _pibp_clang)
  set(_pibp_clang clang)
endif()
if(NOT _pibp_clangxx)
  set(_pibp_clangxx clang++)
endif()

# --gcc-toolchain and --sysroot let clang find the musl headers, the C++
# standard library, and the static startup objects in the cross sysroot.
set(_pibp_musl_flags
  "--target=${MUSL_TRIPLE} --gcc-toolchain=${MUSL_CROSS} --sysroot=${MUSL_CROSS}/${MUSL_TRIPLE}")

set(CMAKE_C_COMPILER "${_pibp_clang}")
set(CMAKE_CXX_COMPILER "${_pibp_clangxx}")
set(CMAKE_C_FLAGS_INIT "${_pibp_musl_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_pibp_musl_flags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")
