# Building pibp

## Requirements

- CMake ≥ 3.17
- C and C++17 compilers (GCC or Clang)
- pthreads
- git, when using FetchContent dependency sources (system zlib and local
  FetchContent source directories avoid fetching)
- NASM when using the optional ISA-L provider on x86-64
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

By default the build fetches zlib-ng 2.3.3 (zlib-compatible API) and
libdeflate 1.26 into the build directory.  zlib-ng provides the streaming
compressor used by the independent-chunk path and the streaming decoder
fallback; libdeflate handles complete raw DEFLATE streams, small buffered PNG
decode, and checksums.  The zlib API implementation is selectable: upstream
zlib can be fetched or taken from the system instead of zlib-ng.  An optional
ISA-L 2.32.1 provider is disabled by default and can be enabled with
`-DPIBP_DEFLATE_ISAL=ON` for streaming and one-shot DEFLATE plus checksums.
Parallel `piBP` decompression uses the bundled single-header `include/pidb.h`
library, compiled through `src/pidb_impl.cpp`.  Nothing is installed
system-wide by default.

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

The `pibp` component installs the binary, `pibp.h` and the generated
`pibp_version.h`, README, LICENSE, and the documentation under
`share/doc/pibp` (the guides are in `share/doc/pibp/docs`, including the
[C API guide](api.md)).

## Linking against libpibp

The build produces `libpibp` as a static archive (`pibp_static`) and, unless
`PIBP_BUILD_SHARED=OFF`, a shared library (`pibp_shared`).  Both expose only
the public C API from `include/pibp.h` and generated `pibp_version.h`;
internal C++ symbols and backend providers are hidden in the shared library.

### CMake package targets

The installed CMake package provides two public targets:

- `pibp::shared` — the shared library
- `pibp::static` — the static library

In-tree builds also provide these names as aliases for `pibp_shared` and
`pibp_static`.  Consumers should use only the `pibp::` target names, never the
internal target names or private provider libraries.

Minimal consumer:

```cmake
cmake_minimum_required(VERSION 3.20)
project(pibp_consumer LANGUAGES C)

find_package(pibp CONFIG REQUIRED)

add_executable(example main.c)
target_link_libraries(example PRIVATE pibp::shared)
```

Version-aware lookup works against the project version:

```cmake
find_package(pibp 0.8 CONFIG REQUIRED)
```

Static consumer:

```cmake
cmake_minimum_required(VERSION 3.20)
project(pibp_static_consumer LANGUAGES C)

find_package(pibp CONFIG REQUIRED)

add_executable(example main.c)
target_link_libraries(example PRIVATE pibp::static)
```

For a custom installation prefix:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
cmake --install build --prefix "$HOME/.local" --component pibp

cmake -S consumer -B consumer-build \
  -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build consumer-build -j
```

`pibp::shared` propagates `PIBP_USE_SHARED` automatically for Windows DLL
consumers and carries the public include directory
`<prefix>/include`.  Static consumers do not inherit `PIBP_USE_SHARED`.
C++ consumers can include `pibp.h` directly through the same targets; there is
no separate public C++ API.

The installed package uses the normal CMake export mechanism.  The original
build directory and FetchContent source directories are not needed after
installation.

### Provider dependency behavior

Provider implementation details remain private, but the selected dependency
model determines what the installed package carries:

- **`PIBP_ZLIB_PROVIDER=ZLIB_NG`** (default): the selected zlib-ng static
  archive is installed as a private companion archive under
  `<libdir>/pibp/` and referenced by `pibp::static` through a private package
  helper target.  `pibp::shared` embeds it privately; consumers do not need
  to discover or link zlib-ng.
- **`PIBP_ZLIB_PROVIDER=ZLIB`** (FetchContent upstream zlib): the selected
  upstream zlib static archive is installed the same way as a private
  companion archive.  No zlib-ng source or package is required by consumers.
- **`PIBP_ZLIB_PROVIDER=ZLIB_SYSTEM`**: no zlib archive is installed.  The
  package configuration discovers system zlib with `find_dependency(ZLIB)`
  and the static target exposes `ZLIB::ZLIB`.  The shared library retains a
  runtime dependency on the system zlib (for example `libz.so.1` on Linux).
- **libdeflate enabled** (`PIBP_DEFLATE_LIBDEFLATE=ON`, default): the selected
  libdeflate static archive is installed under `<libdir>/pibp/` and referenced
  only by `pibp::static` through a private helper target; `pibp::shared`
  embeds it privately.  Shared consumers do not link libdeflate.
- **libdeflate disabled** (`PIBP_DEFLATE_LIBDEFLATE=OFF`): no libdeflate
  archive or dependency is installed or referenced by the package.
- **ISA-L enabled** (`PIBP_DEFLATE_ISAL=ON`, default OFF): the selected ISA-L
  static archive is installed under `<libdir>/pibp/` and referenced only by
  `pibp::static` through a private helper target; `pibp::shared` embeds it
  privately.  Shared consumers do not link ISA-L.
- **ISA-L disabled** (`PIBP_DEFLATE_ISAL=OFF`, default): no ISA-L archive or
  dependency is installed or referenced by the package.
- **Backend-only builds** (`PIBP_BACKEND_ONLY=ON`): do not install a public
  `pibp` CMake package or public PNG/APNG libraries.  They build only the
  private backend test layer.
- **`PIBP_BUILD_SHARED=OFF`**: the package exports only `pibp::static`; build
  the default configuration to provide both `pibp::shared` and
  `pibp::static`.

`Threads::Threads` is discovered by the package configuration and propagated
for static linking; `m` is linked only on platforms where it is needed.  The
provider archives installed under `<libdir>/pibp/` are package-private
implementation files, not public backend targets.

### Static linking and C/C++ runtime details

The public API is C, but the implementation is C++.  CMake's imported
`pibp::static` target records its C/C++ link languages, so a CMake C consumer
linking `pibp::static` is linked with the C++ linker and resolves transitive
provider dependencies automatically.

A consumer that links `libpibp.a` manually without CMake must provide the C++
runtime/linker as well as the installed private provider archives (or system
zlib when configured with `ZLIB_SYSTEM`), pthreads, and `m` on platforms where
applicable.  For example, a manual static link using zlib-ng and libdeflate
uses `libpibp.a`, `lib/pibp/libpibp-zlib.a`,
`lib/pibp/libpibp-libdeflate.a`, `-lstdc++`, `-lpthread`, and `-lm`; add
`lib/pibp/libpibp-isal.a` when ISA-L is enabled.

### Installed layout

A normal installation contains:

```text
bin/pibp
include/pibp.h
include/pibp_version.h
lib/libpibp.a
lib/libpibp.so*                    (when PIBP_BUILD_SHARED=ON)
lib/pibp/libpibp-zlib.a            (ZLIB_NG or ZLIB providers)
lib/pibp/libpibp-libdeflate.a      (when libdeflate is enabled)
lib/pibp/libpibp-isal.a            (when ISA-L is enabled)
lib/cmake/pibp/pibpConfig.cmake
lib/cmake/pibp/pibpConfigVersion.cmake
lib/cmake/pibp/pibpTargets.cmake
share/doc/pibp/...
```

The exact static-provider filenames use the platform's static-library
prefix/suffix.  No private source headers, backend interfaces, provider
adapters, test files, or build-directory paths are installed.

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
| `PIBP_BUILD_SHARED` | ON | Build the shared `libpibp` library |
| `PIBP_DEFLATE_ZLIB` | ON | Enable the zlib-compatible DEFLATE provider |
| `PIBP_DEFLATE_LIBDEFLATE` | ON | Enable the libdeflate DEFLATE provider |
| `PIBP_DEFLATE_ISAL` | OFF | Enable the optional ISA-L DEFLATE provider |
| `PIBP_ZLIB_PROVIDER` | `ZLIB_NG` | zlib implementation: `ZLIB_NG`, `ZLIB`, or `ZLIB_SYSTEM` |
| `PIBP_BACKEND_ONLY` | OFF | Build only the private DEFLATE backend layer and its tests |
| `PIBP_TEST_HOOKS` | OFF | Private test-only worker failure injection; not a public API |

`PIBP_MIMALLOC` cannot be combined with `PIBP_SANITIZE`; `PIBP_STATIC`
cannot be combined with `PIBP_SANITIZE` either.  With GCC or Clang the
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
| `MUSL_TRIPLE` | host-derived | musl target triple (Zig and clang builds) |
| `STATIC` | 0 | Fully static executable |
| `SHARED` | 1 | Build shared `libpibp` (`PIBP_BUILD_SHARED`) |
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

Set `ZIG=/path/to/zig` if Zig is not in `PATH`.  The default musl target
triple follows the host architecture (`x86_64-linux-musl` or
`aarch64-linux-musl`); override it with `MUSL_TRIPLE=<triple>` when crossing.
The equivalent CMake command:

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

## Selecting the zlib implementation

`PIBP_ZLIB_PROVIDER` selects the implementation behind the existing
zlib-compatible adapter:

| Value | Source | API |
| --- | --- | --- |
| `ZLIB_NG` (default) | FetchContent zlib-ng 2.3.3 | zlib-compatible API (`ZLIB_COMPAT=ON`, `z_stream`) |
| `ZLIB` | FetchContent upstream zlib 1.4 | upstream zlib API |
| `ZLIB_SYSTEM` | System zlib via `find_package(ZLIB)` | system upstream zlib API |

```bash
# Default: zlib-ng compatibility API
cmake -S . -B build

# Upstream zlib fetched at a pinned revision
cmake -S . -B build -DPIBP_ZLIB_PROVIDER=ZLIB

# System-installed upstream zlib / zlib headers and library
cmake -S . -B build -DPIBP_ZLIB_PROVIDER=ZLIB_SYSTEM
```

With the `make` wrapper, pass the selection through `CMAKE_FLAGS_EXTRA`, for
example `make CMAKE_FLAGS_EXTRA="-DPIBP_ZLIB_PROVIDER=ZLIB_SYSTEM"`.

Only the selected implementation is fetched and linked; selecting upstream
zlib does not fetch zlib-ng, and selecting zlib-ng does not fetch upstream
zlib.  The selected headers and library always come from the same provider.
The adapter uses only documented zlib API functions and types; upstream zlib
and zlib-ng compatibility mode are both supported for full PNG/APNG builds.

**Native zlib-ng API is not supported.**  The adapter targets the
zlib-compatible `z_stream` API, not zlib-ng's separate native `zng_stream` API.
Setting `PIBP_ZLIB_PROVIDER=ZLIB_NG_NATIVE` is rejected with a clear
configuration error; use `ZLIB_NG` instead.

`PIBP_DEFLATE_ZLIB=OFF` disables the zlib-compatible provider entirely (no
zlib source is fetched).  `PIBP_DEFLATE_LIBDEFLATE=OFF` disables the
libdeflate provider.  `PIBP_DEFLATE_ISAL=OFF` (the default) disables the
optional ISA-L provider.  At least one provider must be enabled.  The default
zlib-ng fetch disables zlib-ng's Chorba CRC32 implementation
(`WITH_CRC32_CHORBA=OFF`), because its large-buffer path uses a 128 KiB stack
buffer that would overflow musl's default 128 KiB thread stacks when
checksums run on a worker or caller thread; the resulting CRC-32 values and
public API are unchanged.

## ISA-L provider

`PIBP_DEFLATE_ISAL=ON` enables the optional ISA-L 2.32.1 provider.  It is
supported on x86-64, AArch64, RISC-V 64, and ppc64le; x86-64 builds require
NASM.  It provides raw DEFLATE one-shot and streaming compression, raw and
zlib one-shot and streaming decompression, and CRC-32/Adler-32 updates.
ISA-L does not implement Adler-32 combine; that operation uses the
zlib-compatible provider when enabled, otherwise the portable checksum
fallback.  ISA-L's native levels are 0..3; pibp maps the public level range
as 0 -> 0, 1..2 -> 1, 3..6 -> 2, and 7..9 -> 3 (the same grouping as ISA-L's
zlib shim, so the default pibp level 6 selects ISA-L level 2).

```bash
# ISA-L only (full PNG/APNG build)
cmake -S . -B build -DPIBP_DEFLATE_ZLIB=OFF \
  -DPIBP_DEFLATE_LIBDEFLATE=OFF -DPIBP_DEFLATE_ISAL=ON

# ISA-L for streaming with libdeflate for one-shot paths and checksums
cmake -S . -B build -DPIBP_DEFLATE_ZLIB=OFF \
  -DPIBP_DEFLATE_LIBDEFLATE=ON -DPIBP_DEFLATE_ISAL=ON

# ISA-L adds no dependency when disabled (the default)
cmake -S . -B build
```

ISA-L is fetched from the pinned upstream commit only when enabled.  To build
offline, point `FETCHCONTENT_SOURCE_DIR_ISAL` at a local checkout.

The full PNG/APNG implementation requires streaming compression and
decompression operations.  The libdeflate provider supplies one-shot
operations, checksums, and raw/zlib one-shot decompression, but does not
provide streaming compression or decompression.  The zlib-compatible and
ISA-L providers supply streaming operations.  Therefore a full build with
`PIBP_DEFLATE_ZLIB=OFF`, `PIBP_DEFLATE_ISAL=OFF`, and
`PIBP_DEFLATE_LIBDEFLATE=ON` fails at configure time with a clear message.
The libdeflate provider alone can still be built and tested with
`PIBP_DEFLATE_ZLIB=OFF -DPIBP_DEFLATE_ISAL=OFF -DPIBP_BACKEND_ONLY=ON`.

## Compression backends

All PNG/APNG DEFLATE work goes through the private generic backend interface in
`src/deflate_backend.hpp`; zlib-specific code is confined to
`src/deflate_zlib.cpp`, libdeflate-specific code to
`src/deflate_libdeflate.cpp`, and ISA-L-specific code to
`src/deflate_isal.cpp`.  PNG/APNG code does not include zlib, libdeflate, or
ISA-L headers or call their APIs directly.

With libdeflate enabled (the default), the current selection policy chooses it
for one-shot paths where the whole input is available:

- non-interlaced single-chunk and `--cutoff` encoding,
- APNG frame compression,
- `piBP` chunk decompression,
- buffered decode of small non-animated PNGs (including interlaced input),
- PNG CRC-32 and zlib Adler-32 checksums.

The selected streaming provider supplies the streaming API used by the
independent-chunk compressor, by `--interlace` single-stream encoding, and by
PNG decode when the small-image buffered path is not selected (larger or
weakly compressed images and APNG default streams).  When ISA-L is enabled it
is selected for streaming over the zlib-compatible provider (priority 75 over
50).  On a zlib-only build all paths use the selected zlib implementation,
including one-shot compression/decompression and checksums.  On an ISA-L-only
build ISA-L handles both streaming and one-shot paths and CRC-32/Adler-32
updates, while Adler-32 combine uses the portable fallback; with ISA-L and
libdeflate, libdeflate handles one-shot paths and checksum updates and ISA-L
handles streaming.  When a zlib-compatible provider is also enabled it
supplies Adler-32 combine.
Parallel `piBP` decompression is provided by the bundled `include/pidb.h`
engine.  On the 593-file sample (4.30 GB raw; all 593 files encoded; measured
with pibp 0.8.1), the parallel default encoded in 13.9 s wall time and produced
751.333 MB.  Forcing a single stream with `--cutoff 131072` took 37.6 s wall
time with 30% less CPU and produced 745.494 MB, 0.78% smaller.  Across 181
valid APNG files (13.19 GB raw with frames), encoding took 18.3 s and produced
1151.521 MB at 722.6 MB/s wall.  Details and per-size results are in
[developer benchmarks](benchmarks-dev.md#compression-backends).

## Backend selection and lifecycle

Providers are registered by the build-generated
`pibp_deflate_registration.cpp` unit with fixed priorities: libdeflate 100,
the optional ISA-L provider 75, the zlib-compatible provider 50, and the
portable checksum fallback 10.  Each provider descriptor carries a stable
`implementation_id` used only as a tie-breaker (libdeflate 1, zlib 2, checksum
fallback 3, ISA-L 4); the diagnostic name is never used for selection.
Operation selection is independent per operation family (one-shot compression,
streaming compression, one-shot decompression, streaming decompression,
CRC-32, Adler-32, Adler-32 combine):

1. The provider must be initialized successfully and ready.
2. The operation kind and stream format must match exactly.
3. Every required capability bit must be present in the operation descriptor;
   missing capabilities are never downgraded.
4. For compression operations, the requested level must be within the
   operation's declared range.
5. Among matching operations, the highest registration priority wins.  Equal
   priorities are broken deterministically by the lower `implementation_id`,
   independent of registration order.  If one provider declares multiple
   matching descriptors, the first in its descriptor array is used.

An exact-descriptor request bypasses priority and tie-breaking but still
enforces all of the constraints above.  There is no emulation of a missing
streaming operation by a one-shot operation.  Checksum selection is
independent of DEFLATE provider selection; the checksum fallback remains
available in backend-only and libdeflate-only builds.

Provider `init_once` hooks run at most once, during `initialize()`, before
worker threads start.  A provider whose initialization fails is marked failed
and skipped by selection while other providers remain usable; `initialize()`
returns the first failure and does not rerun failed or successful hooks.  The
library's `initialize_backends()` continues with the ready providers after a
partial initialization failure; requesting an operation that no ready provider
supports fails through selection.
Registration is intended to happen only at startup (or through test hooks);
selection and registry access are mutex-protected and concurrent contexts use
isolated per-context state.  Wrappers own each created state exactly once.
When an operation lacks `cap_stream_reset`, wrapper `reset()` destroys and
recreates the state, reporting `out_of_memory` if recreation fails.  Wrappers
are non-copyable and non-movable.

Changing `PIBP_ZLIB_PROVIDER` or `PIBP_DEFLATE_ISAL` in an existing build
directory reconfigures the selected dependency targets and rebuilds correctly.
Previously downloaded unused FetchContent trees under `_deps` may remain on
disk but are not linked or referenced by the new configuration.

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
  `12731092979c6d07f42da27da673a9f6c7b13586`, fetched only with
  `PIBP_ZLIB_PROVIDER=ZLIB_NG`
- upstream zlib 1.4, pinned commit
  `99623ef7097352da7993ba614161fd6a311e046e`, fetched only with
  `PIBP_ZLIB_PROVIDER=ZLIB`
- system zlib via `find_package(ZLIB)` with
  `PIBP_ZLIB_PROVIDER=ZLIB_SYSTEM` (no zlib fetch)
- mimalloc, pinned commit
  `a959ed113802407dfc01bc6a53a5a60fc6ec6f54`, fetched only with
  `PIBP_MIMALLOC=ON`
- libdeflate 1.26, pinned commit
  `92e6a0db9fa848d742f9eb286c92afc60f2c3dda`, fetched only when
  `PIBP_DEFLATE_LIBDEFLATE=ON`
- ISA-L 2.32.1, pinned commit
  `7c3479e0a9dac17f448603ec1ad64c7c625f530c`, fetched only when
  `PIBP_DEFLATE_ISAL=ON`
- pidb 1.0.0, vendored single-header C library at `include/pidb.h`, compiled
  through `src/pidb_impl.cpp`

CMake fetches enabled third-party dependency sources into the build directory;
they are not committed.  `include/pidb.h` is part of the source tree, and
parallel `piBP` decoding uses it as described in
[pidb integration](pidb-integration.md).  To build offline, point
`FETCHCONTENT_SOURCE_DIR_ZLIBNG`, `FETCHCONTENT_SOURCE_DIR_ZLIB`,
`FETCHCONTENT_SOURCE_DIR_MIMALLOC`, `FETCHCONTENT_SOURCE_DIR_LIBDEFLATE`, or
`FETCHCONTENT_SOURCE_DIR_ISAL` at local checkouts as appropriate and set
`FETCHCONTENT_FULLY_DISCONNECTED=ON`.  Alternatively, use
`PIBP_ZLIB_PROVIDER=ZLIB_SYSTEM` for a system-installed zlib.

## Tests and benchmarks

```bash
make test
# or
python3 tests/integration.py build/pibp
make test-api
```

The integration suite covers standard PNG, palette and low-bit-depth images,
lossless truecolor-to-palette conversion, interlacing, APNG, `piBP` round trips,
malformed inputs, resource limits, and every filter strategy.  `make test-api`
builds and runs the C and C++ public-API tests in `tests/api_*.c` and
`tests/api_version_cpp.cpp`, including error handling, legacy and streaming
I/O callbacks, versioned frame metadata, custom allocator ownership/failure
coverage, metadata, `piBP` output, and API correctness checks.  The private
backend tests build on demand with
`cmake --build build --target pibp_deflate_backend_test`.  Benchmark helpers:

```bash
python3 bench/sweep.py --pibp build/pibp --mode threads image.png
python3 bench/filters.py --pibp build/pibp image1.png image2.png
```

See [benchmarks](benchmarks.md), [developer benchmarks](benchmarks-dev.md), and
[experimental filters](experimental-filters.md) for the measured results.
