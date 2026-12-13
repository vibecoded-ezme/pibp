# Building pibp

## Requirements

- CMake ≥ 3.17
- A C++17 compiler (GCC or Clang)
- pthreads
- git, for fetching pinned dependency sources
- Python 3 for the integration tests and benchmark helpers

`make` is optional; the CMake commands work directly.  Zig is needed only for
the default static musl target.  The clang musl target needs a musl C++ cross
sysroot.

## Quick build

```bash
make
```

The binary is `build/pibp`.  `make V=1` shows the compiler commands, `make
O=dir` changes the build directory, and `make help` lists every target and
variable.  Or use CMake directly:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The build fetches zlib-ng 2.3.3 into the build directory and uses its
zlib-compatible API.  Nothing is installed system-wide by default.

## Install

```bash
make install PREFIX=$HOME/.local
# or, after a normal build:
cmake --install build --prefix /usr/local --component pibp
```

`DESTDIR` is supported for staged installs:

```bash
make install DESTDIR=/tmp/stage PREFIX=/usr
```

The `pibp` component installs the binary, README, LICENSE, and the documentation
under `share/doc/pibp` (the guides are in `share/doc/pibp/docs`).

## Build options

CMake options:

| Option | Default | Meaning |
| --- | --- | --- |
| `PIBP_STATIC` | OFF | Link a fully static executable where supported |
| `PIBP_NATIVE` | OFF | Compile with `-march=native -mtune=native` |
| `PIBP_LTO` | OFF | Enable interprocedural optimization |
| `PIBP_SANITIZE` | OFF | AddressSanitizer + UndefinedBehaviorSanitizer |
| `PIBP_MIMALLOC` | OFF | Link the pinned mimalloc allocator |

`PIBP_MIMALLOC` cannot be combined with `PIBP_SANITIZE`.  With GCC or Clang the
build uses `-Wall -Wextra -Wpedantic`, stack protector, format-security checks,
`_GLIBCXX_ASSERTIONS`, and RELRO/NOW on Unix-like targets.

Make variables:

| Variable | Default | Meaning |
| --- | --- | --- |
| `V` | 0 | Verbose build |
| `O` | `build` | Build directory |
| `JOBS` | detected CPUs | Parallel build jobs |
| `BUILD_TYPE` | `Release` | CMake build type |
| `DESTDIR` | empty | Install staging directory |
| `PREFIX` | `$HOME/.local` | Install prefix |
| `TOOLCHAIN` | empty | CMake toolchain file |
| `CROSS_COMPILE` | empty | Compiler prefix |
| `STATIC` | 0 | Fully static executable |
| `NATIVE` | 0 | `-march=native` |
| `LTO` | 0 | Link-time optimization |
| `MIMALLOC` | 0 | mimalloc allocator |

## Static glibc build

```bash
make STATIC=1
```

This passes `-static` (and `-no-pie` for GCC) to the linker.  On glibc it
produces a portable static executable; on platforms that do not support fully
static executables the build warns or falls back.

## Static musl with Zig

Zig supplies musl and libc++, so no separate musl C++ toolchain is needed:

```bash
make musl
make install-musl PREFIX=$HOME/.local
```

Set `ZIG=/path/to/zig` if Zig is not in `PATH`.  The equivalent CMake command:

```bash
cmake -S . -B build-musl -DCMAKE_TOOLCHAIN_FILE=cmake/musl-zig.cmake \
  -DPIBP_STATIC=ON -DPIBP_MIMALLOC=ON
cmake --build build-musl -j
```

`make musl` enables mimalloc by default.  **On musl, mimalloc is still worth
using**: it reduces musl's allocator overhead under the parallel encoder and
decoder, though the gain is smaller than in earlier releases.  Measured on the
4130×3024 test image, it improved parallel `piBP` decoding by about 14%,
1024×1024 encoding by 10%, and large-image encoding by 2–5%; the smallest
images were unchanged or slightly slower.  It costs up to roughly 29 MiB of
additional peak RSS.  Disable it with `make musl MUSL_MIMALLOC=0`.

## Static musl with clang

Clang can be the compiler when a musl C++ cross sysroot is available:

```bash
make musl-clang MUSL_CROSS=/path/to/x86_64-linux-musl-cross
make install-musl-clang PREFIX=$HOME/.local
```

The sysroot supplies musl and its C++ runtime (musl.cc toolchains use GCC's
libstdc++).  Arch's `musl-clang` alone is C-only and cannot build `pibp`
without such a sysroot.  `MUSL_CROSS` may also be exported in the environment;
`MUSL_TRIPLE` selects another target triple, and `CLANG`/`CLANGXX` select the
compiler executables.

Equivalent CMake invocation:

```bash
MUSL_CROSS=/path/to/x86_64-linux-musl-cross \
  cmake -S . -B build-musl-clang \
    -DCMAKE_TOOLCHAIN_FILE=cmake/clang-musl.cmake \
    -DPIBP_STATIC=ON -DPIBP_MIMALLOC=ON
cmake --build build-musl-clang -j
```

## mimalloc on glibc

```bash
make MIMALLOC=1
# or
cmake -S . -B build -DPIBP_MIMALLOC=ON
```

mimalloc is an optional allocator; the glibc default is fine on most systems.
It is most useful on musl, where `make musl` enables it automatically.

## Cross-compilation

Set `CROSS_COMPILE` for a compiler prefix, or pass a CMake toolchain file:

```bash
make CROSS_COMPILE=aarch64-linux-gnu-
make TOOLCHAIN=/path/to/toolchain.cmake
```

## Pinned dependencies

- zlib-ng 2.3.3, pinned commit
  `12731092979c6d07f42da27da673a9f6c7b13586`
- mimalloc, pinned commit
  `a959ed113802407dfc01bc6a53a5a60fc6ec6f54`, fetched only with
  `PIBP_MIMALLOC=ON`

CMake fetches dependency sources into the build directory; they are not
committed.  To build offline, point `FETCHCONTENT_SOURCE_DIR_ZLIBNG` and
`FETCHCONTENT_SOURCE_DIR_MIMALLOC` at local checkouts and set
`FETCHCONTENT_FULLY_DISCONNECTED=ON`.

## Tests and benchmarks

```bash
make test
# or
python3 tests/integration.py build/pibp
```

The integration suite covers standard PNG, palette and low-bit-depth images,
interlacing, APNG, `piBP` round trips, malformed inputs, resource limits, and
every filter strategy.  Benchmark helpers:

```bash
python3 bench/sweep.py --pibp build/pibp --mode threads image.png
python3 bench/filters.py --pibp build/pibp image1.png image2.png
```

See [benchmarks](benchmarks.md), [developer benchmarks](benchmarks-dev.md), and
[experimental filters](experimental-filters.md) for the measured results.
