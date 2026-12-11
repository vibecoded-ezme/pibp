# pibp

`pibp` (parallel independent blocks for PNG) is a parallel PNG re-encoder.
It reads an existing PNG or APNG, re-filters its rows, and compresses the
image data in independent chunks.  Its own multi-chunk output carries a
private `piBP` chunk so a later run can decode those chunks in parallel.

Palette and bit-depth reduction are not implemented yet; the pixel format is
preserved.

## Usage

```bash
pibp input.png output.png
pibp -b 128 -p 0 input.png output.png
pibp -b 64 -l 9 --filter adaptive input.png output.png
```

Options:

```text
-b N           Target uncompressed chunk size in KiB (default 128)
-p N           Worker threads for encoding and decoding
               (0 = all logical CPUs, default)
-l N           Compression level 0..9 (default 6)
    --cutoff N Single-shot threshold in KiB (default: same as -b)
    --filter F Row filter: 0..4, adaptive, or auto (default)
-o FILE        Output path (alternative to positional OUTPUT)
-f             Overwrite an existing output file
-v             Print chunk, decode, and size information
-h, --help     Show this help
-V, --version  Show the version
```

`--cutoff` controls when the encoder uses one compressed chunk (with no worker
pipeline) instead of the parallel path.  `--cutoff 0` always uses the chunked
path; a very large cutoff always uses the single-shot path.

The defaults are **auto filter search, 128 KiB chunk size, and 128 KiB
cutoff**, based on the measurements in
[`docs/benchmarks-dev.md`](docs/benchmarks-dev.md).  On a 12-thread
machine, 128 KiB keeps medium images parallel while costing about 1–2% in
ratio on them and about 3% on a large detailed photograph compared with
512 KiB.  Below roughly 128 KiB of filtered data, one-shot and chunked
encoding are equally fast.  Use a larger `-b` when ratio matters more; use
`-l 9` only when encoding time is not a concern.
The `bench/sweep.py` helper reproduces the chunk-size, cutoff, and thread-scaling
measurements.  On the 37 MB test image at level 6, `-p 12` is about 1.7× faster
than single-threaded libdeflate, 2.0× faster than single-threaded zlib-ng, and
6.6× faster than single-threaded zlib; at level 9 it is about 2.3×, 4.1×, and
12× faster, with a ratio within 1.5% of the best single-stream result.
User-facing results are in `docs/benchmarks.md`; the defaults and their
supporting measurements are in `docs/benchmarks-dev.md`.

## How it works

- A normal PNG is inflated and unfiltered sequentially.  If the input carries
  valid `piBP` metadata, has at least 256 KiB of filtered data, and more than
  one worker is available, each chunk is inflated independently and its rows
  are unfiltered in parallel.  Adam7 interlaced inputs are de-interlaced and
  written back as progressive images.
- Rows are grouped into chunks of roughly `-b` bytes of filtered data.  The
  first row of every chunk uses only `None` or `Sub`, so each chunk can later
  be unfiltered without the previous chunk.
- The default filter strategy is `auto`: a sample of boundary rows plus a few
  contiguous blocks is compressed with each of `None`, `Sub`, `Up`, `Average`,
  `Paeth`, and the per-row adaptive heuristic.  The smallest sample wins and
  the whole image uses that strategy.  `--filter` can force one strategy.
- Each chunk is compressed with zlib-ng's raw DEFLATE encoder.  Non-final
  chunks end with `Z_SYNC_FLUSH`; the last chunk ends with `Z_FINISH`.
- The chunks are concatenated into one standard zlib stream inside the IDAT
  chunks, with a normal zlib header and Adler-32.  Standard PNG decoders read
  the result without any special support.
- PNG ancillary chunks are preserved in their original before/after IDAT
  positions.  The IDAT chunks are rewritten.
- APNG animation chunks (`acTL`, `fcTL`, `fdAT`) are preserved byte-for-byte.
  Only the default image in IDAT is re-encoded, so the animation frames keep
  their original compressed data.

## piBP chunk

When the image uses more than one chunk, `pibp` writes a private ancillary
chunk named `piBP` after the image data and other trailing chunks, just before
`IEND`.  The chunk name is private
(`i`), ancillary (`p`), reserved-bit-clean (`B`), and unsafe-to-copy (`P`), so
editors that modify the image should drop it.  The payload is big-endian:

```text
u8   version (1)
u8   flags (bit 0: independent chunks, bit 1: constrained first-row filters,
            bit 2: IDAT boundaries match chunks)
u16  reserved
u32  target chunk size in bytes
u32  chunk count
u64  total uncompressed filtered bytes
u8   zlib header size (2)
u8   zlib Adler-32 trailer size (4)
u16  reserved
per chunk:
  u64  offset of the raw DEFLATE bytes in the concatenated IDAT payload
  u32  compressed size
  u32  uncompressed size
```

The offsets are absolute within the concatenated IDAT payload.  For the first
chunk the raw DEFLATE data starts after the two-byte zlib header; the last
chunk's compressed size excludes the four-byte Adler-32 trailer.  To decode in
parallel, `pibp` inflates each chunk independently after appending an empty
fixed-Huffman final block to the non-final ones, unfilters the rows of each
chunk, and combines the per-chunk Adler-32 values before checking the trailer.
The metadata must be IDAT-aligned: each entry has to match exactly one IDAT
chunk, and the offsets, sizes, zlib wrapper, and checksum must all agree.  Any
mismatch is rejected instead of being silently ignored.

The metadata is written after the image data so the encoder can stream IDAT
chunks without buffering the whole compressed image first.  A seekable decoder
can scan the chunk list, find `piBP`, and then seek back to the IDAT data.

## Resource limits

Untrusted input is bounded so a malformed file cannot request an arbitrarily
large allocation:

- image width and height: at most 1,000,000 pixels each
- raw pixel data: at most 512 MiB
- filtered scanline data: at most 512 MiB plus 1 MiB of filter bytes
- compressed IDAT data: at most 512 MiB
- input file: at most 1 GiB
- stored ancillary chunks: at most 256 MiB total and 64 MiB each

The input must be a regular file.  Output paths that are symlinks or
non-regular files are refused, and `-f` will not replace the input file itself.
Chunk types, chunk ordering, PLTE/tRNS combinations, APNG sequence numbers and
frame bounds, IDAT continuity, and trailing data after `IEND` are validated
strictly; malformed files are rejected.

## Build

```bash
make
make V=1 O=/tmp/pibp-build
make STATIC=1
```

The binary is `build/pibp`.  The build fetches zlib-ng 2.3.3 and uses the
zlib-compatible API.  `make V=1` shows compiler commands, `make O=dir` changes
the build directory, and `make install DESTDIR=stage PREFIX=/usr` stages an
install.  `make help` lists all targets and variables.

A fully static glibc build is available with `make STATIC=1`.  Zig can target
musl with its bundled libc and libc++, so no separate musl C++ toolchain is
needed:

```bash
make musl
make install-musl PREFIX=$HOME/.local
```

Set `ZIG=/path/to/zig` if Zig is not in `PATH`.  `make musl` enables mimalloc
by default.  **On musl, mimalloc is highly recommended**: it removes most of
musl's allocator overhead under the parallel encoder and decoder.  Measured on
the 4130×3024 test image, it improved parallel `piBP` decoding by about 12%,
end-to-end encoding by 8–17%, and small-image encoding by up to 50%, at a
cost of roughly 7–38 MiB of additional peak RSS.  Disable it with
`make musl MUSL_MIMALLOC=0`; use `make MIMALLOC=1` for an optional mimalloc
glibc build.

The equivalent CMake command is:

```bash
cmake -S . -B build-musl -DCMAKE_TOOLCHAIN_FILE=cmake/musl-zig.cmake \
  -DPIBP_STATIC=ON -DPIBP_MIMALLOC=ON
cmake --build build-musl -j
```

`make install PREFIX=$HOME/.local` installs the glibc binary and documentation;
`make install-musl` installs the musl build.

## Limitations

- Interlaced input is always written back as a progressive (non-interlaced)
  image.  Interlaced APNG is rejected because de-interlacing the default image
  would make the animation frames inconsistent.
- A `piBP` chunk is always validated.  Parallel decoding uses multiple
  workers only when there is at least 256 KiB of filtered data; smaller files
  decode the independent chunks on one worker.  Files without `piBP` use the
  regular sequential decoder.
- The encoder does not implement palette/bit-depth reduction.  It re-encodes
  the existing pixel format.
- Adaptive filtering and chunking trade some ratio for parallel speed.  Use a
  larger `-b` for better ratio and a smaller one for more parallelism.
