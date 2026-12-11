# pibp

`pibp` (parallel independent blocks for PNG) is a parallel PNG re-encoder.
It reads an existing PNG or APNG, re-filters its rows, and compresses the
image data in independent chunks that can later be decoded in parallel.

This is an early implementation focused on the encoder.  Parallel decoding
and palette/bit-depth reduction are not implemented yet.

## Usage

```bash
pibp input.png output.png
pibp -b 128 -p 0 input.png output.png
pibp -b 64 -l 9 --filter adaptive input.png output.png
```

Options:

```text
-b N           Target uncompressed chunk size in KiB (default 128)
-p N           Worker threads (0 = all logical CPUs, default)
-l N           Compression level 0..9 (default 6)
    --cutoff N Single-shot threshold in KiB (default: same as -b)
    --filter F Row filter: 0..4, adaptive, or auto (default)
-o FILE        Output path (alternative to positional OUTPUT)
-f             Overwrite an existing output file
-v             Print chunk and size information
-h, --help     Show this help
-V, --version  Show the version
```

`--cutoff` controls when the encoder uses one compressed chunk (with no worker
pipeline) instead of the parallel path.  `--cutoff 0` always uses the chunked
path; a very large cutoff always uses the single-shot path.

The defaults are **auto filter search, 128 KiB chunk size, and 128 KiB
cutoff**, based on the measurements in
[`docs/benchmarks-dev.md`](docs/benchmarks-dev.md).  On a 12-thread
machine, 128 KiB keeps medium images parallel while costing about 0.7% in
ratio on large images compared with 512 KiB.  Below roughly 128 KiB of filtered
data, one-shot and chunked encoding are equally fast.  Use a larger `-b` when
ratio matters more; use `-l 9` only when encoding time is not a concern.
The `bench/sweep.py` helper reproduces the chunk-size, cutoff, and thread-scaling
measurements.  On the 44 MB test image at level 6, `-p 12` is about 2.5× faster
than single-threaded libdeflate, 4.8× faster than single-threaded zlib-ng, and
15× faster than single-threaded zlib, with a ratio within about 1% of the best
single-stream result.  User-facing results are in `docs/benchmarks.md`; the
defaults and their supporting measurements are in `docs/benchmarks-dev.md`.

## How it works

- The input PNG is decoded and unfiltered sequentially.  Adam7 interlaced
  inputs are de-interlaced and written back as progressive images.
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
chunk's compressed size excludes the four-byte Adler-32 trailer.  A decoder can
read each chunk, append an empty fixed-Huffman final block to non-final chunks,
and inflate it independently.

The metadata is written after the image data so the encoder can stream IDAT
chunks without buffering the whole compressed image first.  A seekable decoder
can scan the chunk list, find `piBP`, and then seek back to the IDAT data.

## Build

```bash
make
make STATIC=1
```

The binary is `build/pibp`.  The build fetches zlib-ng 2.3.3 and uses the
zlib-compatible API.  `make help` lists targets and variables.

A fully static build is available with `make STATIC=1`.  For musl, point the
compiler variables at a musl-targeted C++ toolchain:

```bash
CC=x86_64-linux-musl-gcc CXX=x86_64-linux-musl-g++ \
  make STATIC=1 BUILD_DIR=build-musl
```

`make install PREFIX=$HOME/.local` installs the binary and documentation.

## Limitations

- Interlaced input is always written back as a progressive (non-interlaced)
  image.  Interlaced APNG is rejected because de-interlacing the default image
  would make the animation frames inconsistent.
- No parallel decoding yet; the `piBP` chunk is written for that future step.
- The encoder does not implement palette/bit-depth reduction.  It re-encodes
  the existing pixel format.
- Adaptive filtering and chunking trade some ratio for parallel speed.  Use a
  larger `-b` for better ratio and a smaller one for more parallelism.
