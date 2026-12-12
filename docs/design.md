# Design

`pibp` is deliberately small: a PNG/APNG reader, a row-filter selector, a
parallel chunk compressor, a streaming writer, and a parallel decoder for its
own chunk metadata.  The compressed output is still one ordinary PNG with one
standard zlib stream.

## Layers

- **Reader** (`src/png_read.cpp`): validates the chunk structure, inflates and
  unfilters the default image, de-interlaces Adam7 input, and preserves
  safe-to-copy ancillary chunks plus the APNG chunks.  Unsafe-to-copy chunks
  that pibp does not interpret are dropped; `--keep-safe` retains the standard
  color chunks (`cHRM`, `gAMA`, `iCCP`, `sBIT`, `sRGB`, `cICP`) whose meaning
  does not depend on the compressed byte stream.  A valid `piBP` chunk selects
  the parallel decoder.
- **Chunk planner** (`src/png_write.cpp`): groups scanlines into independent
  blocks of roughly `-b` bytes of filtered data.
- **Filter selector** (`src/png_write.cpp`): chooses one row filter per row, or
  searches strategies for the whole image.
- **Compressor**: zlib-ng raw DEFLATE per chunk.  A worker pool compresses
  chunks in order-independent batches.
- **Writer**: streams IDAT chunks as they complete, then appends the private
  `piBP` layout chunk and `IEND`.
- **piBP decoder**: inflates, unfilters, and Adler-32-combines each chunk in
  parallel when the input carries valid metadata.

## Independent chunks

Rows are grouped into chunks of about `-b` bytes of filtered data.  Every chunk
is compressed as its own raw DEFLATE stream:

- Non-final chunks end with `Z_SYNC_FLUSH` and an empty final block.
- The final chunk ends with `Z_FINISH`.
- The chunks are concatenated into one zlib stream with a normal two-byte
  header and one Adler-32 trailer.

The first row of every chunk uses only `None` or `Sub`, because the decoder
must be able to unfilter that row without the previous chunk.  This is the only
ratio concession to chunk independence.  Chunks are compressed in parallel and
written in order.

`piBP` records the chunk offsets and sizes so a later `pibp` run can inflate
each chunk independently.  The exact layout and validation rules are in
[technical notes](technical.md#pibp-chunk).

## Filter selection

`auto` is the default.  It samples boundary rows plus a few contiguous blocks,
compresses the sample with each of the six fast strategies (`None`, `Sub`,
`Up`, `Average`, `Paeth`, and MinSum), and applies the smallest result to the
whole image.  This avoids a full trial on large images.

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

## Parallel encoding

The encoder processes chunks in batches of roughly twice the worker count.  A
worker owns a zlib-ng stream and compresses a batch slice; results are emitted
in chunk order.  This keeps memory bounded and avoids a producer/consumer queue
for the common case.

Chunk size and the single-shot cutoff interact:

- Below `--cutoff` bytes of filtered data, the image is compressed as one chunk
  with no worker pool.
- Above it, the chunked path is used.
- The default cutoff tracks `-b` (128 KiB).

Larger chunks improve ratio but leave workers idle on small images; smaller
chunks improve parallelism at a small ratio cost.  The default values and
measurements are in [developer benchmarks](benchmarks-dev.md).

## Parallel decoding

A normal PNG is inflated and unfiltered sequentially because the zlib stream and
row filters are one continuous sequence.  With valid `piBP` metadata, decoding
takes the chunked path:

1. Validate the metadata against the IDAT boundaries and sizes.
2. Inflate each chunk independently after appending an empty final block to
   non-final chunks.
3. Unfilter each chunk's rows in parallel.
4. Combine the per-chunk Adler-32 values and check the trailer.

Parallel decoding is used only when at least 256 KiB of filtered data is
available and more than one worker is requested; otherwise the sequential
decoder is faster.

## Threads

`-p 0` uses every logical CPU, capped at 64.  An explicit `-p N` uses exactly
`N` workers.  The same value controls encoding and `piBP` decoding.  The output
is deterministic and independent of the worker count.

## Memory and trade-offs

Resource caps and the exact validation rules are in
[technical notes](technical.md#resource-limits).  In normal operation the
largest allocations are the unfiltered raster (at most 512 MiB), the filtered
data (at most 512 MiB plus filter bytes), and one compressed batch.  Per-worker
scratch for the heuristic filters is small; `lz77` uses a 256 KiB hash table and
`lz77entropy` a generation-stamped hash head of up to 512 KiB.

The design trades a little ratio for parallel speed: independent chunks break
long-range matches at chunk boundaries, and non-final chunks pay a sync flush.
The defaults keep that cost to about 1–3% on the benchmark images while making
encoding and `piBP` decoding scale across cores.

## Limitations

- Interlaced input is written back as a progressive image.  Interlaced APNG is
  rejected because de-interlacing the default image would make the animation
  frames inconsistent.
- Palette and bit-depth reduction are not implemented; the pixel format is
  preserved.
- `piBP` is private metadata.  Other decoders ignore it and still decode the
  standard zlib stream.
