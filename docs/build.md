# Building pibp

## Requirements

- CMake ≥ 3.17
- C and C++17 compilers (GCC or Clang)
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
O=dir` changes the build directory, and `make help` lists the build targets and
variables.  Or use CMake directly:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The build fetches zlib-ng 2.3.3 and libdeflate 1.26 into the build directory.
zlib-ng provides the streaming compressor used by the independent-chunk path
and the streaming decoder fallback; libdeflate handles complete raw DEFLATE
streams, small buffered PNG decode, and checksums.  Parallel `piBP`
decompression uses the bundled single-header `include/pidb.h` library, compiled
through `src/pidb_impl.cpp`.  Nothing is installed system-wide by default.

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
| `PIBP_FORCE_SCALAR` | OFF | Disable SIMD row filtering and unfiltering |

`PIBP_MIMALLOC` cannot be combined with `PIBP_SANITIZE`.  With GCC or Clang the
build uses `-Wall -Wextra -Wpedantic`, stack protector, format-security checks,
`_GLIBCXX_ASSERTIONS`, and RELRO/NOW on Unix-like targets.
`PIBP_FORCE_SCALAR` (or `make FORCE_SCALAR=1`) compiles out the x86-64
SSE2/SSSE3/SSE4.1/AVX2/AVX-512 and AArch64 NEON row-unfilter paths, the
x86-64 and NEON forward Paeth and MinSum row-filter kernels
(`src/filter_x86.cpp`, `src/filter_neon.cpp`), and uses the portable scalar
implementations.

Make variables:

| Variable | Default | Meaning |
| --- | --- | --- |
| `V` | 0 | Verbose build |
| `O` | `build` | Build directory |
| `MUSL_O` | `build-musl` | Zig musl build directory |
| `MUSL_CLANG_O` | `build-musl-clang` | clang musl build directory |
| `JOBS` | detected CPUs | Parallel build jobs |
| `BUILD_TYPE` | `Release` | CMake build type |
| `DESTDIR` | empty | Install staging directory |
| `PREFIX` | `$HOME/.local` | Install prefix |
| `TOOLCHAIN` | empty | CMake toolchain file |
| `CROSS_COMPILE` | empty | Compiler prefix |
| `ZIG` | `zig` | Zig executable for the musl build |
| `CLANG` | `clang` | clang executable for clang-musl builds |
| `CLANGXX` | `clang++` | clang++ executable for clang-musl builds |
| `MUSL_CROSS` | empty | musl C++ cross toolchain root (clang) |
| `MUSL_TRIPLE` | `x86_64-linux-musl` | musl target triple (clang) |
| `STATIC` | 0 | Fully static executable |
| `NATIVE` | 0 | `-march=native` |
| `LTO` | 0 | Link-time optimization |
| `MIMALLOC` | 0 | mimalloc allocator |
| `MUSL_MIMALLOC` | 1 | mimalloc for the musl build |
| `FORCE_SCALAR` | 0 | Disable SIMD row filtering and unfiltering |
| `CMAKE_FLAGS_EXTRA` | empty | Extra CMake arguments |

## Static glibc build

```bash
make STATIC=1
```

This passes `-static` (and `-no-pie` for GCC) to the linker.  On glibc it
produces a portable static executable.  On macOS CMake warns and leaves a
dynamic executable; other targets rely on linker support for `-static`.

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

`make musl` enables mimalloc by default.  Static musl builds measured with
Clang 23.1.7 and an `x86_64-linux-musl` cross sysroot showed mimalloc reducing
parallel `piBP` decode time by about 24%, smallest-image time by about 13%,
1024×1024 encoding time by about 8%, medium-image encoding time by about 7%,
single-thread Sub time by about 4%, and large-image encoding time by about 1%.
It adds up to roughly 20 MiB of additional peak RSS on encoder workloads and
27 MiB on parallel decode.  Disable it with `make musl MUSL_MIMALLOC=0`.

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

## Compression backends

libdeflate handles the paths where the whole input is available:

- non-interlaced single-chunk and `--cutoff` encoding,
- APNG frame compression,
- `piBP` chunk decompression,
- buffered decode of small non-animated PNGs (including interlaced input),
- PNG CRC-32 and zlib Adler-32 checksums.

zlib-ng provides the streaming API used by the independent-chunk compressor,
by `--interlace` single-stream encoding, and by PNG decode when the small-image
buffered path is not selected (larger or weakly compressed images and APNG
default streams).  Parallel `piBP` decompression is provided
by the bundled `include/pidb.h` engine.  On the 569-file sample (4.30 GB raw; all 569
files encoded; measured with pibp 0.7.3), the parallel default encoded in
15.8 s wall time and produced 808.399 MB.  Forcing a single stream with
`--cutoff 131072` took 38.7 s wall time with 30% less CPU and produced
797.358 MB, 1.37% smaller.  Across 181 valid APNG files (13.19 GB raw with
frames), encoding took 18.4 s and produced 1151.521 MB at 715.1 MB/s wall.
Details and per-size results are in
[developer benchmarks](benchmarks-dev.md#compression-backends).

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
- libdeflate 1.26, pinned commit
  `92e6a0db9fa848d742f9eb286c92afc60f2c3dda`
- pidb 1.0.0, vendored single-header C library at `include/pidb.h`, compiled
  through `src/pidb_impl.cpp`

CMake fetches the third-party dependency sources into the build directory; they
are not committed.  `include/pidb.h` is part of the source tree, and parallel
`piBP` decoding uses it as described in
[pidb integration](pidb-integration.md).  To build offline, point `FETCHCONTENT_SOURCE_DIR_ZLIBNG`,
`FETCHCONTENT_SOURCE_DIR_MIMALLOC`, and `FETCHCONTENT_SOURCE_DIR_LIBDEFLATE`
at local checkouts and set `FETCHCONTENT_FULLY_DISCONNECTED=ON`.

## Tests and benchmarks

```bash
make test
# or
python3 tests/integration.py build/pibp
```

The integration suite covers standard PNG, palette and low-bit-depth images,
lossless truecolor-to-palette conversion, interlacing, APNG, `piBP` round trips,
malformed inputs, resource limits, and every filter strategy.  Benchmark helpers:

```bash
python3 bench/sweep.py --pibp build/pibp --mode threads image.png
python3 bench/filters.py --pibp build/pibp image1.png image2.png
```

See [benchmarks](benchmarks.md), [developer benchmarks](benchmarks-dev.md), and
[experimental filters](experimental-filters.md) for the measured results.
