# Design

`pibp` is deliberately small: a PNG/APNG reader, a row-filter selector, a
parallel chunk compressor, a streaming writer, and a parallel decoder for its
own chunk metadata.  The compressed output is still one ordinary PNG with one
standard zlib stream.

## Layers

- **Reader** (`src/png_read.cpp`): validates the chunk structure, inflates and
  unfilters the default image, de-interlaces Adam7 input, and decodes every
  APNG frame from its `fdAT` stream.  By default safe-to-copy ancillary chunks
  and the standard color chunks (`cHRM`, `gAMA`, `iCCP`, `sBIT`, `sRGB`,
  `cICP`) are kept, plus internally handled `tRNS` and APNG frame metadata.
  Other unsafe-to-copy chunks are dropped.  `--strip-safe`, `--strip-all`,
  `--strip LIST`, and `--keep LIST` select stricter stripping or an explicit
  keep list.  A valid `piBP` chunk selects the parallel decoder.
- **Palette reducer** (`src/png_write.cpp`): converts 8-bit truecolor images
  with at most 256 exact RGBA colors to indexed PNGs, sharing one palette
  across the default image and APNG frames.
- **Chunk planner** (`src/png_write.cpp`): groups scanlines into independent
  blocks of roughly `-b` bytes of filtered data.
- **Filter selector** (`src/png_write.cpp`): chooses one row filter per row, or
  searches strategies for the whole image.
- **Compressor**: zlib-ng raw DEFLATE per independent chunk.  A persistent
  worker pool compresses chunks in order-independent waves.  Complete raw
  DEFLATE streams (single-chunk and `--cutoff` encoding plus APNG frames) use
  libdeflate, which also decompresses `piBP` chunks and computes
  CRC-32/Adler-32 checksums.
- **Writer**: streams IDAT chunks as they complete, then writes re-encoded
  `fcTL`/`fdAT` frame groups, the private `piBP` layout chunk, and `IEND`.
- **piBP decoder**: describes each independent chunk as a `pidb_block` and
  uses the bundled single-header `include/pidb.h` library (`src/pidb_impl.cpp`)
  to schedule parallel inflate/filter work, unfilter, and combine per-chunk
  Adler-32 values.  See [`pidb-integration.md`](pidb-integration.md).

## Independent chunks

Rows are grouped into chunks of about `-b` bytes of filtered data.  Every chunk
is compressed as its own raw DEFLATE stream:

- Non-final chunks end with `Z_SYNC_FLUSH` and an empty final block.
- The final chunk ends with `Z_FINISH`.
- The chunks are concatenated into one zlib stream with a normal two-byte
  header and one Adler-32 trailer.

The first row of every chunk uses only `None` or `Sub`, because the decoder
must be able to unfilter that row without the previous chunk.  Fixed `Up`,
`Average`, and `Paeth` requests therefore choose the better of `None` and `Sub`
on that row instead of silently referencing the previous chunk.  This is the
only ratio concession to chunk independence.  Chunks are compressed in parallel
and written in order.

`piBP` records the chunk offsets and sizes so a later `pibp` run can inflate
each chunk independently.  The exact layout and validation rules are in
[technical notes](technical.md#pibp-chunk).

## APNG frames

The reader decodes each frame's rectangle from its `fdAT` stream using the same
unfilter and Adam7 pass logic as the default image.  Frame pixels are kept in
the IHDR sample format.  The writer re-filters and recompresses each frame with
the selected filter strategy and emits a fresh `fcTL`/`fdAT` group in the
original order and with the original rectangle, delay, dispose, and blend
metadata.  Compressed frame data is split across `fdAT` chunks of at most
8 MiB, with consecutive sequence numbers, so large frames do not create a
single oversized chunk.  The default-image frame still uses the re-encoded IDAT
stream.
Interlaced APNG input is de-interlaced frame by frame; `--interlace`
re-interlaces the default image and each frame independently.

## Filter selection

`auto` is the default.  It samples boundary rows plus a few contiguous blocks,
compresses the sample with each of the six fast strategies (`None`, `Sub`,
`Up`, `Average`, `Paeth`, and MinSum), and applies the smallest result to the
whole image.  This avoids a full trial on large images.  With `--interlace`,
`auto` instead trials those strategies on Adam7 pass rows and picks one per
pass, also comparing a single uniform choice and keeping whichever sample
compresses best.

`--filter` accepts oxipng-compatible numbers `0`–`9`, pibp extras `10`–`13`
(`runlength`, `conditionalentropy`, `lz77`, `lz77entropy`), names, ranges,
`all` (`0-13`), `fast` (`0,13`), and `good` (`0,8,9,13`).  A list encodes every
candidate fully and keeps the smallest output, so it is never worse than the
best listed candidate.  `fast` uses two selectors and `good` uses four; both
trade some size for fewer full encodes than the old six-strategy preset.
`auto` stays the cheap default.

Additional opt-in selectors still emit only standard PNG filter bytes `0`–`4`;
they differ only in how the row filter is chosen.  See
[experimental filters](experimental-filters.md) for their definitions and
measurements.  The `lz77` and `lz77entropy` selectors estimate DEFLATE match
coverage and symbol cost; they do not change the PNG format.  When several
related selectors are requested, the expensive analysis is shared: `lz77` and
`lz77entropy` reuse one greedy parse, and `bigrams`, `bigent`, and
`conditionalentropy` reuse one bigram-count pass.

The first row of each chunk is restricted to `None`/`Sub` for every strategy,
so all filters remain independently decodable.

Row filter application specializes the pixel size (1, 2, 3, 4, or 6 bytes) at
compile time.  That removes the `x >= bpp` branch from the inner loop and turns
the shifted load into a constant offset, which lets both GCC and Clang
vectorize Sub, Average, and Paeth as well as Up.  With a runtime pixel size
Clang only vectorized Up.  The arithmetic and the emitted filter bytes are
unchanged.

## Parallel encoding

Worker threads, their zlib-ng streams, and their filter scratch state are
created once per image.  Chunks are grouped into waves of roughly twice the
worker count; a worker compresses its slice of a wave while the main thread
emits the previous wave's results in order.  Two wave buffers are kept alive, so
memory stays bounded without re-creating threads or scratch tables per batch.
The wave batch is also capped so one wave holds at most 128 MiB of filtered
input, which bounds memory for very large `-b` values.

Chunk size and the single-shot cutoff interact:

- Below `--cutoff` bytes of filtered data, the image is compressed as one chunk
  with no worker pool.
- Above it, the chunked path is used.
- The default cutoff tracks `-b` (128 KiB); `--cutoff 0` always uses the
  chunked path, which is useful for testing and benchmarking.

Larger chunks improve ratio but leave workers idle on small images; smaller
chunks improve parallelism at a small ratio cost.  The default values and
measurements are in [developer benchmarks](benchmarks-dev.md).

## Interlaced output

`--interlace` is a testing aid.  It gathers the seven Adam7 passes from the
in-memory raster and filters each pass row against the previous row of the same
pass.  `auto` selects a filter strategy per pass by trialling the six fast
strategies on samples of that pass, and falls back to one uniform strategy when
that compresses better.  Because pass rows cannot be decoded independently, the
output is a single deflate stream with one IDAT and no `piBP`; `-b` and `-p`
have no effect on the chunk layout.  Filtering and compression are done one pass
at a time, so only the current pass is resident rather than the whole raster.
APNG frames are interlaced individually with their own Adam7 pass layouts.

## Parallel decoding

A normal PNG is inflated and unfiltered sequentially because the zlib stream and
row filters are one continuous sequence.  Without `piBP`, this happens while the
IDAT chunks are read: a block of rows (at most 256 KiB) is inflated, unfiltered
against the previous output row, and discarded, so neither the compressed
stream nor a whole-image filtered raster is retained.  With valid `piBP`
metadata, decoding takes the chunked path:

1. Validate the metadata against the IDAT boundaries and sizes.
2. Inflate each chunk independently after appending an empty final block to
   non-final chunks.
3. Unfilter each chunk's rows in parallel.
4. Combine the per-chunk Adler-32 values and check the trailer.

The bundled `include/pidb.h` library runs the chunk jobs in parallel and
supplies per-block validation, worker-state lifetimes, and SYNC_FLUSH scratch
handling; pibp's inflate callback uses libdeflate and a reusable group-sized
filtered buffer per worker, so the decoder does not keep a whole-image filtered
copy.  The total filtered buffers held by the parallel decoder are capped at
128 MiB.  Once the default image is decoded, the
compressed IDAT stream and `piBP` metadata are released before APNG frames are
decoded.  For streamed (non-piBP) input, each APNG frame is decoded as soon as
its last `fdAT` chunk ends, so only one frame's compressed data is alive at a
time.

Parallel decoding is used only when at least 256 KiB of filtered data is
available and more than one worker is requested; otherwise the sequential
decoder is faster.

### Row unfiltering

Row unfiltering is inherently sequential: Average and Paeth depend on the
pixel to the left in the row being produced, and every filter except None and
Sub depends on the previous row.  The decoder nevertheless removes most of the
per-byte overhead:

- On x86-64, SSE2 code processes 8-bit 3- and 4-byte pixels one pixel at a
  time for Sub, Average, and Paeth, and 16 bytes at a time for Up.
- AVX2 is detected with CPUID and `XGETBV` and widens Up to 32 bytes.
- On little-endian AArch64, Advanced SIMD (NEON) handles the same 3- and
  4-byte Sub, Average, and Paeth pixels and 16-byte Up rows.  ASIMD is part of
  the AArch64 baseline, so no runtime dispatch is needed.
- The scalar fallback specializes 1-, 2-, 3-, and 4-byte pixels, so palette and
  16-bit gray/alpha rows vectorize too.  6- and 8-byte pixels keep the
  runtime-size loop.
- Other architectures and big-endian AArch64 use the scalar path.

The SIMD and scalar paths produce identical bytes, so the output does not
depend on the host CPU.

## Threads

`-p 0` uses every logical CPU, capped at 64.  An explicit `-p N` uses exactly
`N` workers.  The same value controls encoding and `piBP` decoding.  The output
is deterministic and independent of the worker count.

## Memory and trade-offs

Resource caps and the exact validation rules are in
[technical notes](technical.md#resource-limits).  In normal operation the
largest allocations are the unfiltered raster (at most 512 MiB), one row block
or Adam7 pass for decoding (at most 256 KiB plus one row), and the bounded
compressed waves for encoding.  Decoded APNG frames share the same 512 MiB
raw-pixel budget with the default image, and a single frame is capped at
256 MiB.  Compressed frame data is capped at 512 MiB per frame and 512 MiB
across the whole animation.  Only one frame's filtered and compressed buffers
are alive at a time.
Per-worker scratch for the heuristic filters is small; both `lz77` and
`lz77entropy` use a shared generation-stamped hash head of up to 512 KiB.

The design trades a little ratio for parallel speed: independent chunks break
long-range matches at chunk boundaries, and non-final chunks pay a sync flush.
The defaults keep that cost to about 1–3% on the benchmark images while making
encoding and `piBP` decoding scale across cores.  Complete-stream work uses
libdeflate; zlib-ng's streaming interface remains the right fit for the
sync-flushed fragments in the parallel path.

## Limitations

- Interlaced input is written back as a progressive image by default;
  `--interlace` produces Adam7 output for testing.  Interlaced APNG input is
  de-interlaced frame by frame and interlaced output re-interlaces each frame.
- Palette conversion is exact and needs at most 256 distinct RGBA colors;
  larger color sets are not quantized and keep their input format.
- `piBP` is private metadata.  Other decoders ignore it and still decode the
  standard zlib stream.
