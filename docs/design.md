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
- **Palette reducer** (`src/png_write.cpp`): when enabled (CLI default;
  opt-in in the library), converts 8-bit truecolor images with at most 256
  exact RGBA colors to indexed PNGs, sharing one palette across the default
  image and APNG frames.
- **Chunk planner** (`src/png_write.cpp`): groups scanlines into independent
  blocks of roughly `-b` bytes of filtered data.
- **Filter selector** (`src/filter.cpp`): chooses one row filter per row, or
  searches strategies for the whole image.
- **Compressor**: the selected streaming provider (zlib-ng compatibility API
  by default, upstream/system zlib, or the optional ISA-L provider) produces
  raw DEFLATE per independent chunk and for the interlaced single-stream
  output.  A persistent worker pool compresses chunks through a bounded
  in-flight pipeline.  Complete raw DEFLATE streams (non-interlaced
  single-chunk and `--cutoff` encoding plus APNG frames) use the selected
  one-shot provider (libdeflate when enabled, otherwise ISA-L or the selected
  zlib implementation), which also decompresses `piBP` chunks, decodes small
  buffered PNG images, and computes checksums.  Provider selection is internal
  and preserves independent operation selection and capability checks.
- **Writer**: streams IDAT chunks in order as they complete, then writes re-encoded
  `fcTL`/`fdAT` frame groups, retained trailing ancillary chunks, the private
  `piBP` layout chunk, and `IEND`.
- **piBP decoder**: describes each independent chunk as a `pidb_block` and
  uses the bundled single-header `include/pidb.h` library (`src/pidb_impl.cpp`)
  to schedule parallel inflate/filter work, unfilter, and combine per-chunk
  Adler-32 values.  See [`pidb-integration.md`](pidb-integration.md).

## Independent chunks

Rows are grouped into chunks of about `-b` bytes of filtered data.  Every chunk
is compressed as its own raw DEFLATE stream:

- Non-final chunks end at a `Z_SYNC_FLUSH` boundary (an empty stored block
  without a final DEFLATE block).
- The final chunk ends with `Z_FINISH`.
- The chunks are concatenated into one zlib stream with a normal two-byte
  header and one Adler-32 trailer.  When a chunk is decoded independently, an
  empty final fixed-Huffman block (`0x03 0x00`) is appended to each non-final
  chunk before inflation; `pidb` performs this append in its per-worker scratch
  buffer.

The first row of every chunk uses only `None` or `Sub`, because the decoder
must be able to unfilter that row without the previous chunk.  Fixed `Up`,
`Average`, and `Paeth` requests therefore choose the better of `None` and `Sub`
on that row instead of silently referencing the previous chunk.  This is the
only filter-choice concession to chunk independence; in addition, chunk
boundaries break long-range matches and non-final chunks pay a sync flush.
Chunks are compressed in parallel and written in order.

`piBP` records the chunk offsets and sizes so a later `pibp` run can inflate
each chunk independently.  The exact layout and validation rules are in
[technical notes](technical.md#pibp-chunk).

## APNG frames

The reader decodes each frame's rectangle from its `fdAT` stream using the same
unfilter and Adam7 pass logic as the default image.  Frame pixels are kept in
the IHDR sample format.  Because each frame is a complete independent zlib
stream, completed frames are decoded in parallel on worker threads; the
compressed input and concurrent raw-buffer work are bounded.  The writer
filters and compresses non-default frames in parallel with per-worker
one-shot compressors (libdeflate when enabled, otherwise ISA-L or zlib),
reusing each worker's filtered/output buffers across frames, then
emits fresh `fcTL`/`fdAT` groups in the original order and with the original
rectangle, delay, dispose, and blend metadata.  Frame-decode workers likewise
reuse one codec state and row/pass scratch buffers across frames.  Compressed
frame data is split across `fdAT` chunks of at most 8 MiB, with consecutive
sequence numbers, so large frames do not create a single oversized chunk.  The
default-image frame still uses the re-encoded IDAT stream.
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
related selectors are requested, the default image's independent chunks share
the expensive analysis: `lz77` and `lz77entropy` reuse one greedy parse, and
`bigrams`, `bigent`, and `conditionalentropy` reuse one bigram-count pass.

For the default image's independent chunks, the first row of each chunk is
restricted to `None`/`Sub` for every strategy, so all chunks remain
independently decodable.

Row filter application specializes the pixel size (1, 2, 3, 4, or 6 bytes) at
compile time.  That removes the `x >= bpp` branch from the inner loop and turns
the shifted load into a constant offset, which lets both GCC and Clang
vectorize Sub and Average as well as Up.  Forward filtering keeps filter
application, selection heuristics, sampling, and row-group/APNG/Adam7
filtering in `src/filter.cpp`; the row kernels dispatch to
`src/filter_scalar.cpp` (portable Paeth/MinSum), `src/filter_x86.cpp`, or
`src/filter_neon.cpp`.  Paeth processing runs in parallel across each row: 16 bytes per iteration on
x86-64-v1 (SSE2), x86-64-v2 (SSSE3/SSE4.1), and little-endian AArch64 NEON,
32 bytes on x86-64-v3 (AVX2), and 64 bytes on x86-64-v4 (AVX-512F/BW/VL).
The same byte-lane Paeth selection (with the third distance clamped to 255,
which preserves the winner and tie order) drives the vectorized MinSum cost
loop at the same widths on x86-64 and NEON.  Other
architectures and `PIBP_FORCE_SCALAR` builds use the scalar loops.  The
arithmetic and the emitted filter bytes are unchanged.

## Parallel encoding

Worker threads, their compression streams, and their filter scratch state are
created once per image.  Compressed groups are passed through a bounded ring of
slots, initially about twice the worker count; workers claim the next group as
soon as a slot is free and the main thread emits completed slots in group order,
freeing them for reuse.  This keeps workers busy without waiting at a barrier
for the slowest group, while memory stays bounded without re-creating threads
or scratch tables.  The ring budget is 128 MiB, which bounds in-flight group
input for very large `-b` values; an oversized one-row group falls back to the
serial path with one group-sized buffer.

Chunk size and the single-shot cutoff interact:

- At or below `--cutoff` bytes of filtered data, the image is compressed as one
  chunk with no worker pool.
- Above it, the chunked path is used.
- In the CLI, the default cutoff tracks `-b` (128 KiB); the library's
  `pibp_set_block_size()` and `pibp_set_cutoff()` defaults are independent.
  `--cutoff 0` always uses the chunked path, which is useful for testing and
  benchmarking.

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
at a time through the selected streaming interface, so only the current pass is
resident rather than the whole raster.
APNG frames are interlaced individually with their own Adam7 pass layouts.

## Parallel decoding

A normal PNG without `piBP` is decoded in one of two ways.  Small
non-animated images whose input file, filtered scanlines, and raw raster
together fit in a 96 MiB budget, and whose input file is at most 15/16 of the
raw raster, buffer the complete compressed stream and inflate it with the selected
one-shot provider (libdeflate when enabled, otherwise ISA-L or zlib) into an
uninitialized filtered buffer.  Non-interlaced rasters
unfilter in place for one worker or less than 4 MiB of raster data, and
otherwise unfilter into a separate raw buffer with a horizontal strip wavefront
(up to eight strips); this keeps peak memory near the roughly 100 MiB
small-image target without staging source rows.  Interlaced rasters unfilter
bounded Adam7 pass blocks through the same wavefront and scatter them into the
progressive raster; decoded buffers are pre-faulted before worker writes.
Stored or weakly compressed inputs, larger images, and APNG default streams
stream through the selected streaming provider while the chunks are read: a
block of rows (at most 256 KiB) is inflated, unfiltered against the previous
output row, and discarded, so neither the compressed stream nor a whole-image
filtered raster is retained (streaming Adam7 input additionally keeps the
current pass buffer until that pass is complete).  Large non-interlaced streams (at least 8 MiB of
filtered data, more than one worker, and rows no wider than 4 MiB)
double-buffer 2 MiB row blocks so the reader inflates the next block while a
background thread unfilters the previous one with the persistent strip
wavefront pool; together with the inflating thread the worker count stays
within the requested thread count.  Other streams, including animated defaults,
unfilter each block synchronously.  APNG frames use the streaming row decoder
for stored, weakly compressed, or interlaced frames, and the one-shot
provider in place
for non-interlaced frames whose compressed data is at most 15/16 of the
filtered raster.  With valid `piBP` metadata, decoding takes the
chunked path:

1. Validate the metadata against the IDAT boundaries and sizes.
2. Inflate each chunk independently after appending an empty final block to
   non-final chunks.
3. Unfilter each chunk's rows in parallel.
4. Combine the per-chunk Adler-32 values and check the trailer.

The bundled `include/pidb.h` library runs the chunk jobs in parallel and
supplies per-block validation, worker-state lifetimes, and SYNC_FLUSH scratch
handling; pibp's inflate callback uses the selected one-shot provider and a reusable group-sized
filtered buffer per worker, so the decoder does not keep a whole-image filtered
copy.  The total filtered buffers held by the parallel decoder are capped at
128 MiB, except that a single group larger than that requires one buffer sized
to the group.  `pidb_block` descriptors are filled directly while the `piBP`
entry table is validated, without an intermediate entry vector.  The raw
`piBP` metadata payload and chunk-size table are released after validation and
before the output raster is allocated; the compressed IDAT stream is released
once the default image is decoded, before APNG frames are decoded.
For streamed (non-piBP) input, each APNG frame is queued to a bounded frame-decode pool when
the next `fcTL` or `IEND` closes it; a worker decodes and unfilters it while the
main thread continues reading.  `piBP` input decodes its non-default frames
through the same pool after the default image.  Compressed frame input and
concurrently allocated raw frame buffers are bounded so parallel decoding does
not retain an unbounded number of frames.

Parallel `piBP` decoding is used only when at least 256 KiB of filtered data
is available and more than one worker is requested; otherwise the sequential
decoder is faster.  (APNG frames are decoded in parallel whenever more than one
worker is available and more than one non-default frame exists.)

### Row unfiltering

Row unfiltering is inherently sequential within a row: Average and Paeth
depend on the pixel to the left in the row being produced, and every filter
except None and Sub depends on the previous row.  The portable implementation
and dispatcher are in `src/unfilter_scalar.cpp` and `src/unfilter.cpp`;
hardware paths live in `src/unfilter_x86.cpp` and `src/unfilter_neon.cpp`, and
`src/unfilter_parallel.cpp` implements the row-parallel wavefront.

The wavefront splits the row into up to eight horizontal strips (pixel-aligned)
and runs one worker per strip.  Strip `k` can process row `y` as soon as strip
`k-1` has finished row `y` (to read the last pixel of the strip to its left) and
it has produced row `y-1` itself; None and Up rows have no left-pixel
dependency and skip the handoff.  The hardware kernels accept the packed left
and upper-left seed pixels, so strips reuse the same SIMD kernels as whole
rows.  Worker progress is published with per-strip atomics on separate cache
lines, and output is byte-identical to the serial decoder for every worker
count.  Small row sets, `-p 1`, and narrow images use the serial path.  The
persistent `UnfilterStripWorkers` pool reuses the same workers across streamed
blocks.

The decoder removes most of the per-byte overhead:

- x86-64-v1 baseline SSE2 processes 8-bit 3- and 4-byte pixels one pixel at a
  time for Sub, Average, and Paeth, and 16 bytes at a time for Up.
- x86-64-v2 (SSSE3/SSE4.1), selected by CPUID, unrolls two pixels per
  iteration for Sub, Average, and Paeth and uses 16-bit absolute-value and
  blend operations for Paeth; Up remains 16 bytes.  Sub uses SIMD prefix sums
  for 1-, 2-, and 4-byte pixels, and the v2 pixel kernels also cover 2-, 6-,
  and 8-byte pixels (gray+alpha and 16-bit RGB/RGBA).
- x86-64-v3 (AVX2) is detected with CPUID and `XGETBV` and widens Up to 32
  bytes.  x86-64-v4 (AVX-512F/BW/VL) checks CPUID and `XGETBV` and widens Up to
  64 bytes.  Both reuse the v2 sequential Sub/Average/Paeth kernels because
  those per-pixel dependencies do not benefit from wider vectors.
- On little-endian AArch64, separate Advanced SIMD (NEON) kernels handle the
  same 3- and 4-byte Sub, Average, and Paeth pixels and 16-byte Up rows.  ASIMD
  is part of the AArch64 baseline, so no runtime dispatch is needed.
- The scalar fallback specializes 1-, 2-, 3-, 4-, 6-, and 8-byte pixels with
  compile-time pixel strides and branchless Paeth; it is used by x86-64-v1 for
  non-3/4-byte formats, other architectures, and `PIBP_FORCE_SCALAR`.
- Other architectures and big-endian AArch64 use the scalar path.
`PIBP_FORCE_SCALAR` compiles out the hardware paths and uses the scalar
implementation.  All paths produce identical bytes, so the output does not
depend on the host CPU.

## Threads

`-p 0` uses every logical CPU, capped at 64.  An explicit `-p N` uses `N`
workers and must be 0..64; larger values are rejected by the CLI.  The same
value controls encoding and decoding
(including `piBP` and APNG frame work).  For a fixed filter mode the output is
deterministic and independent of the worker count; auto-filter sampling uses
a smaller sample budget when the resolved worker count is one, so
single-thread output can differ from multi-thread output.

## Memory and trade-offs

Resource caps and the exact validation rules are in
[technical notes](technical.md#resource-limits).  In normal operation the
largest allocations are the unfiltered raster (at most 512 MiB), a streaming
decode row buffer (at most 256 KiB plus one row, or two buffers of at most
2 MiB plus one row each while the non-interlaced pipeline is active; streaming
interlaced input also holds one Adam7 pass buffer until the pass is complete),
a buffered PNG decode whose input file, filtered raster, and raw raster fit a
96 MiB combined budget (with a bounded Adam7 pass block buffer of at most
about 4 MiB for interlaced input; the overlapping `unfilter_rows_parallel`
API keeps a 2 MiB staging buffer when callers pass overlapping source and
destination), and the bounded compressed-group ring buffer for encoding. Decoded
APNG frames share the same 512 MiB raw-pixel budget with the default image, and
a single frame is capped at 256 MiB.  Compressed frame data is capped at
512 MiB per frame and 512 MiB across the whole animation.  Parallel frame
decoding additionally bounds queued compressed input and concurrent raw-buffer
work (512 MiB compressed input and 768 MiB combined work), and parallel frame
encoding bounds concurrent filtered frame work (256 MiB) plus the APNG
compressed-data budget.
Per-worker scratch for the heuristic filters is small; both `lz77` and
`lz77entropy` use a shared generation-stamped hash head of up to 512 KiB.
The Brute strategy's compressor and trial buffers are reused per worker across
row groups and Adam7 passes, and interlaced filtering appends pass rows
directly into the final filtered buffer rather than keeping a pass-sized copy.
`piBP` metadata is decoded directly from the chunk payload into `pidb` block
descriptors without an intermediate entry vector, and the `piBP` chunk is
written directly from the encoder's entry table without a temporary payload
buffer.

The design trades a little ratio for parallel speed: independent chunks break
long-range matches at chunk boundaries, and non-final chunks pay a sync flush.
The defaults keep that cost to about 1–3% on the benchmark images while making
encoding and `piBP` decoding scale across cores.  In the default build
complete-stream work uses libdeflate, including small buffered PNG decodes;
the selected streaming interface remains the right fit for the sync-flushed
fragments in the parallel path and for larger or APNG streaming decodes.
Builds can select upstream zlib or system zlib instead of zlib-ng, enable the
optional ISA-L provider, or disable libdeflate; backend selection stays
private to the library.


## Public C API plumbing

The public context owns one image state and exposes only opaque handles.
New public structures use a size/version preamble (`pibp_frame_info_v2`,
`pibp_allocator`) while the legacy `pibp_frame_info` layout and getter remain
unchanged for ABI compatibility.  `pibp_get_frame_info_ex()` validates the
caller's size/version and copies only fields that fit, so a newer library never
writes beyond an older caller's structure.

An optional per-context allocator is installed before the context's first
allocation.  Each allocation made through it carries a private header with its
owning callbacks and raw base pointer; C++ containers use a stateless
allocator that obtains the current operation's callbacks from a thread-local
scope (captured by worker wrappers), and every deallocation uses the header's
recorded callbacks.  This makes image transfer between contexts with different
allocators safe without copying pixels.  zlib streams use per-stream
`zalloc`/`zfree`, libdeflate objects use per-object allocator options, and
ISA-L compressor/decompressor state plus level buffers are allocated through
the same path.  Process-wide registry state, filesystem path/error strings,
C++ runtime exception storage, thread-runtime internals, and the bundled `pidb`
engine's own internal context/thread allocations remain on the system allocator
and are documented as limitations; `pidb` worker scratch buffers use the
operation's context allocator.

Legacy and `_ex` callbacks retain the existing whole-image buffering path.  The
`_stream` callbacks use a `StreamInput`/`ByteSink` internal interface:
`FileReader` gains a callback mode that pulls bounded blocks only as chunk
parsing/row inflate needs them (streaming `piBP` input decodes IDAT through the
row decoder and validates the piBP layout after IDAT), while the encoder's
output writers deliver signature/chunks/IDAT/fdAT directly to the callback.
Callbacks execute only on the calling thread; compression/unfilter workers
never call user code.  Multi-candidate filter selection spools complete
candidates to temporary files rather than retaining a complete output buffer
in memory before streaming the selected candidate.

## Limitations

- Interlaced input is written back as a progressive image by default;
  `--interlace` produces Adam7 output for testing.  Interlaced APNG input is
  de-interlaced frame by frame and interlaced output re-interlaces each frame.
- Palette conversion is exact and needs at most 256 distinct RGBA colors;
  larger color sets are not quantized and keep their input format.
- `piBP` is private metadata.  Other decoders ignore it and still decode the
  standard zlib stream.
