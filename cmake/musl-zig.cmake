# Cross-compile a static musl executable with Zig's bundled libc and libc++.
#
# Usage:
#   cmake -S . -B build-musl \
#     -DCMAKE_TOOLCHAIN_FILE=cmake/musl-zig.cmake \
#     -DCMAKE_BUILD_TYPE=Release \
#     -DPIBP_STATIC=ON
#
# Zig must be in PATH, or set ZIG=/path/to/zig in the environment.

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(CMAKE_C_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cc")
set(CMAKE_CXX_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cxx")

# CMake 4.5 asks the linker driver for a dependency file, which Zig's lld
# does not accept.
set(CMAKE_LINK_DEPENDS_USE_LINKER OFF)
