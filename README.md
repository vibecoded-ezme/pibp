# pibp

`pibp` (parallel independent blocks for PNG) is a parallel PNG/APNG re-encoder.
It reads an existing image, re-filters its rows, and compresses the pixel data
in independent chunks.  The output is an ordinary PNG; its own multi-chunk
files also carry a private `piBP` chunk so a later run can decode those chunks
in parallel.

- Parallel encoding with independent IDAT chunks.
- Configurable zlib-compatible streaming provider: zlib-ng 2.3.3
  (compatibility API) by default, or upstream zlib 1.4 via FetchContent or
  system zlib.
- Optional libdeflate 1.26 provider, enabled by default, for complete raw
  DEFLATE streams, small buffered PNG decode, `piBP` block decoding, and
  checksums.  Backend selection is internal; libdeflate alone can build the
  backend-only layer, while full PNG/APNG builds require a streaming provider
  (zlib-compatible or ISA-L).
- Optional ISA-L 2.32.1 provider (`-DPIBP_DEFLATE_ISAL=ON`; disabled by
  default, supported on x86-64/AArch64/RISC-V 64/ppc64le) for streaming and
  one-shot DEFLATE plus CRC-32/Adler-32 updates; pibp levels 0..9 map to
  ISA-L levels 0..3.
- Standard zlib stream; any PNG decoder can read the output.
- Parallel `piBP` decoding for files produced by `pibp`, using the bundled
  single-header `pidb.h` engine (`include/pidb.h`, `src/pidb_impl.cpp`).
- APNG default image and animation frames decoded and re-encoded losslessly;
  `acTL` and `fcTL` metadata are preserved.
- Adam7 input and APNG frames de-interlaced and written as a progressive image
  by default; `--interlace` writes Adam7 output for testing.
- Strict chunk, palette, APNG, and `piBP` validation.
- Lossless palette conversion when an 8-bit truecolor image uses 256 or fewer
  colors.
- Oxipng-compatible filter numbering, `all`, `fast`, `good`, and extras.
- Bounded memory for untrusted input; atomic output replacement.
- Public C API with size/version-aware structures, runtime API version getter,
  optional per-context custom allocators, and genuine incremental `_stream`
  callback I/O in addition to legacy buffered callbacks.

Color reduction is limited to exact palette conversion: 8-bit truecolor images
with at most 256 distinct RGBA colors become indexed PNGs using the smallest
palette bit depth that fits.  Pixels are not quantized; run a tool such as
`pngquant` first if you want to reduce a larger color set.

## Quick start

Requirements: CMake ≥ 3.17, C and C++17 compilers, pthreads, and git.  Python 3
is needed for the tests.

```bash
make
./build/pibp input.png output.png
```

Install under `$HOME/.local`:

```bash
make install PREFIX=$HOME/.local
```

Static glibc, musl with Zig or clang, mimalloc, sanitizers, cross-builds, and
the configurable zlib/libdeflate/ISA-L provider options are covered in the
[build guide](docs/build.md).

## Usage

```bash
pibp input.png output.png
pibp -b 128 -p 0 input.png output.png
pibp -b 64 -l 9 --filter adaptive input.png output.png
pibp --filter 0,1,6,7,8,9 input.png output.png
pibp --filter fast input.png output.png
pibp --filter good input.png output.png
```

Options:

```text
-b N           Target uncompressed chunk size in KiB (default 128,
               4..131072; alias --block-size)
-p N           Worker threads for encoding and decoding
               (0 = all logical CPUs, or 1..64; default 0; alias --threads)
-l N           Compression level 0..9 (default 6; alias --level)
-0..-9         Shorthand for -l 0..9
-o FILE        Output path (alternative to positional OUTPUT)
-f, --force    Overwrite an existing output file
-v, --verbose  Print chunk, decode, and size information
    --cutoff N Single-shot threshold in KiB (0..131072; default: same as -b;
               0 always uses the independent-chunk path)
    --filter L Row filters in oxipng order, comma-separated:
               0 none, 1 sub, 2 up, 3 average, 4 paeth, 5 minsum
               (alias adaptive), 6 entropy, 7 bigrams, 8 bigent, 9 brute
               Names and ranges such as 0-13 are accepted.
               all = 0-13; fast = 0,13; good = 0,8,9,13.
               auto is a pibp-only keyword; with --interlace it
               selects a strategy per Adam7 pass.
               pibp extras: 10 runlength, 11 conditionalentropy,
               12 lz77, 13 lz77entropy
               Default: auto
    --interlace Write an Adam7-interlaced PNG (testing aid; one stream,
               no piBP)
    --strip-safe Strip all unneeded chunks except the standard color
                 chunks cHRM,gAMA,iCCP,sBIT,sRGB,cICP
    --strip-all  Strip all unneeded chunks
    --strip LIST Strip chunks listed in a comma-separated list
    --keep LIST  Keep only chunks listed in a comma-separated list
    --no-palette Keep 8-bit truecolor images as truecolor instead of
               converting images with 256 or fewer colors to an
               indexed palette
    --print-diff Print signed output size change from input,
                 e.g. -0.1%, +5.0%
-h, --help     Show this help; --verbose expands the option list
-V, --version  Show the version
```

The filter numbers match oxipng's `-f`/`--filters`.  A list encodes every
candidate fully and keeps the smallest output, so it is never worse than the
best listed candidate.  `all` means `0-13`.  Two shorter presets are available:
`fast` is `0,13` (None and LZ77Entropy) and `good` is `0,8,9,13` (None, BigEnt,
Brute, and LZ77Entropy).  `auto` remains the default: it samples the six fast
strategies instead of fully encoding every candidate, and it must be used alone
rather than combined with other candidates in a list.  `--cutoff` controls when
the encoder uses one chunk instead of the parallel path.

The extra strategies are numbered 10 `runlength`, 11 `conditionalentropy`,
12 `lz77`, and 13 `lz77entropy`.  They still emit only standard PNG filter
bytes.  Rejected experiments and their measured results are documented in
[experimental filters](docs/experimental-filters.md).

## Compatibility

Output uses only standard PNG filters 0–4 and one standard zlib stream.
Safe-to-copy ancillary chunks keep their original before/after-IDAT positions.
By default the standard color chunks `cHRM`, `gAMA`, `iCCP`, `sBIT`, `sRGB`,
and `cICP` are also retained, since they describe the decoded samples and stay
valid after a lossless re-encode.  Other unsafe-to-copy chunks, including
private chunks and `dSIG`, are dropped unless explicitly named with `--keep`.
`--strip-safe` strips unneeded safe-to-copy chunks but keeps the standard
color chunks; `--strip-all` strips all unneeded chunks; `--strip LIST` removes
the listed chunks; and `--keep LIST` keeps only the listed optional chunks.
PLTE, `tRNS`, the APNG chunks (`acTL`, `fcTL`, `fdAT`), and the private `piBP`
layout are handled internally and always preserved; lists cannot name critical
or internally managed chunks.
APNG frame pixels are decoded with the default image and re-encoded; frame
metadata and playback order are preserved.  Palette conversion shares one
palette across the default image and all frames, and transparent pixels are
stored as `tRNS` entries.  Images with more than 256 colors, 16-bit images, and
images that are already indexed keep their input format.  `--no-palette`
disables the truecolor-to-palette conversion.  The private `piBP` chunk is
ancillary and ignored by other decoders; removing it leaves a valid PNG.

`--interlace` writes Adam7 output for testing.  Interlaced data cannot be split
into independent chunks, so that output uses one stream and omits `piBP`.
Interlaced APNG input is de-interlaced frame by frame, and `--interlace`
re-interlaces the default image and every frame.

The input must be a regular file and is not followed through symlinks.  Output
paths that are symlinks or non-regular files are refused, and `-f` will not
replace the input file itself.

## Layout

```text
pibp/
├── bench/
├── cmake/
├── config/
├── docs/
├── include/
├── src/
├── tests/
├── .gitignore
├── CMakeLists.txt
├── Makefile
├── LICENSE
└── README.md
```

The build fetches pinned dependency sources into the build directory; they are
not committed.  `include/pidb.h` is bundled in the source tree for parallel
`piBP` decompression.

## Documentation

- [C API guide](docs/api.md): context/info ownership, read/write workflows,
  configuration defaults, limits, I/O, threading, and error handling.
- [Build guide](docs/build.md): requirements, CMake options, install, static
  glibc, musl with Zig or clang, mimalloc, tests, and dependencies.
- [Design](docs/design.md): pipeline, independent chunks, filter selection,
  parallel encoding/decoding, threading, and trade-offs.
- [Technical notes](docs/technical.md): `piBP` wire format, IDAT/zlib layout,
  validation rules, resource limits, and I/O safety.
- [Benchmarks](docs/benchmarks.md): throughput, ratio, thread scaling, and
  comparison with zlib, zlib-ng, libdeflate, and other PNG libraries.
- [Developer benchmarks](docs/benchmarks-dev.md): chunk size, cutoff, filter
  search, allocator, and the measurements behind the defaults.
- [Experimental filters](docs/experimental-filters.md): additional selectors,
  their scoring rules, and measured results.
- [pidb integration](docs/pidb-integration.md): how `include/pidb.h` handles
  parallel `piBP` decompression and its decode benchmark.

## License

MIT; see [LICENSE](LICENSE).
