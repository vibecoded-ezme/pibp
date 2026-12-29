# Technical notes

## PNG and APNG handling

`pibp` reads the default image from `IDAT`, validates the chunk structure,
inflates and unfilters it, then writes a new `IDAT` sequence.  By default
ancillary chunk preservation follows the PNG safe-to-copy bit (the case of the
fourth type letter): safe-to-copy chunks keep their original before/after-IDAT
positions.  The standard color chunks `cHRM`, `gAMA`, `iCCP`, `sBIT`, `sRGB`,
and `cICP` are also kept by default: they describe the decoded samples, which
pibp preserves exactly, so they remain valid after re-encoding.  Other
unsafe-to-copy chunks are dropped, because they may depend on the original
encoding; the exceptions are `tRNS` and the APNG animation chunks (`acTL`,
`fcTL`, `fdAT`), whose semantics pibp interprets.  `--strip-safe` drops
safe-to-copy chunks but keeps the six standard color chunks; `--strip-all`
drops all optional chunks; `--strip LIST` drops the listed chunk types;
`--keep LIST` keeps only the listed optional chunk types.  PLTE, `tRNS`,
`acTL`, `fcTL`, `fdAT`, and `piBP` are managed internally and cannot be named
in these lists.  APNG frames are decoded, unfiltered, and re-encoded with the
same resolved filter mode as the default image (with `--interlace` and `auto`,
each image or pass is sampled independently); `acTL` play count, `fcTL`
rectangle, delay, dispose, and blend metadata, and frame order are preserved.

A small non-piBP, non-animated PNG whose input file, filtered scanlines, and
raw raster fit within a 96 MiB combined budget, and whose input file is at most
15/16 of the raw raster, buffers its complete IDAT stream, inflates it with
the selected one-shot provider (libdeflate when enabled, otherwise ISA-L or
zlib) into an uninitialized filtered buffer, and unfilters it into the raster.  Non-interlaced images unfilter in place when there is one worker or
less than 4 MiB of raster data, and otherwise unfilter into a separate raster
with the horizontal strip wavefront (up to eight strips) so source and
destination do not overlap.  Interlaced images unfilter bounded Adam7 pass
blocks through the same wavefront and scatter them into the progressive raster.
Decoded raster storage is allocated without zero-fill and pre-faulted before
worker writes.  This keeps peak RSS near the small-image target of about
100 MiB while using the complete-stream decoder; the zlib header, Adler-32,
exact output size, and consumed input length are all checked.  Stored or
weakly compressed inputs, larger images, and APNG default streams fall back to
streaming decode through the selected streaming provider: non-piBP IDAT data
is inflated and unfiltered incrementally as chunks arrive, holding a row block
(at most 256 KiB plus one row) plus the current Adam7 pass buffer for
interlaced input.  For
large non-interlaced streams (at least 8 MiB filtered, more than one worker,
and rows up to 4 MiB) two 2 MiB row blocks are double-buffered: the reader
inflates the next block while a background thread unfilters the previous block
into the raster with the persistent strip wavefront workers, staying within the
requested total thread count.  Compressed `fdAT` data is accumulated per frame
and queued to the frame-decode pool when the next `fcTL` or `IEND` closes the
frame.  A trailing piBP chunk is detected from the tail of the file; the full
chunk-header scan is only used when a candidate is present or the IEND tail is
malformed.  piBP input is buffered for parallel decoding and its IDAT/`piBP`
buffers are released before APNG frames.  Parallel piBP decoding is delegated
to the bundled single-header `include/pidb.h` library (compiled in
`src/pidb_impl.cpp`): each validated piBP entry is translated directly into a
`pidb_block` without an intermediate entry vector, and pidb schedules the
workers while an inflate callback uses the selected one-shot decompression
provider (libdeflate when enabled, otherwise ISA-L or zlib) and unfilters each
group.
See [`pidb-integration.md`](pidb-integration.md).

APNG frames are independent zlib streams, so completed frames are decoded in
parallel with the requested worker count.  Non-interlaced frames whose
compressed data is at most 15/16 of the filtered raster use the selected
one-shot decoder (libdeflate when enabled, otherwise ISA-L or zlib) in place:
the filtered scanlines and final raster share one buffer.  Stored, weakly compressed, and interlaced
frames use the streaming row decoder.  Frame
decoding uses bounded compressed-input and raw-buffer work budgets, and
streamed input queues each frame when the next `fcTL` or `IEND` closes it.

Adam7 interlaced input is de-interlaced into a progressive raster and written
back as a non-interlaced image.  Interlaced APNG frames are de-interlaced the
same way.  `--interlace` instead writes Adam7 output for testing; that path uses
one stream and omits `piBP`, and interlacing is applied per frame.

Chunk types, ordering, PLTE/tRNS combinations, APNG sequence numbers and frame
bounds, IDAT continuity, and trailing data after `IEND` are validated strictly.
Malformed files are rejected rather than repaired.

## IDAT and zlib layout

The output is a single standard zlib stream split across one or more IDAT
chunks:

- Two-byte zlib header (`0x78` plus a level-dependent FLEVEL/FCHECK byte).
- Raw DEFLATE data for each independent chunk.
- `Z_SYNC_FLUSH` at the end of every non-final chunk (an empty stored block
  without a final DEFLATE block).
- `Z_FINISH` for the final chunk.
- One big-endian Adler-32 trailer over the concatenated filtered bytes.

For independent chunk decoding, an empty fixed-Huffman final block
(`0x03 0x00`) is appended to each non-final chunk before inflation; the `pidb`
decode path does this in its per-worker scratch buffer.

Standard PNG decoders read this without any special support.  The private
`piBP` metadata is not required for decoding.

## piBP chunk

When the image uses more than one chunk, `pibp` writes an ancillary chunk named
`piBP` after the image data and other trailing chunks, immediately before
`IEND`.  The name is private (`i`), ancillary (`p`), reserved-bit-clean (`B`),
and unsafe-to-copy (`P`), so editors that modify the image should drop it.

The payload is big-endian:

```text
u8   version (1)
u8   flags (bit 0: independent chunks,
            bit 1: constrained first-row filters,
            bit 2: IDAT boundaries match chunks)
u16  reserved (0)
u32  target chunk size in bytes
u32  chunk count
u64  total uncompressed filtered bytes
u8   zlib header size (2)
u8   zlib Adler-32 trailer size (4)
u16  reserved (0)
per chunk:
  u64  offset of the raw DEFLATE bytes in the concatenated IDAT payload
  u32  compressed size
  u32  uncompressed size
```

The offsets are absolute within the concatenated IDAT payload.  For the first
chunk the raw DEFLATE data starts after the two-byte zlib header; the last
chunk's compressed size excludes the four-byte Adler-32 trailer.

The metadata is written after the image data so the encoder can stream IDAT
chunks without buffering the whole compressed image first.  A seekable decoder
can scan the chunk list, find `piBP`, and seek back to the IDAT data.

### Validation

`piBP` is validated fail-closed.  The parser requires:

- version 1, flags exactly `0x07`, zero reserved bytes, the expected zlib
  header/trailer sizes, and a chunk size in the supported 4 KiB–128 MiB range;
- a chunk count between 2 and 100,000, matching the payload length;
- exactly one `piBP`, after IDAT and before `IEND`, with no other chunk after
  it;
- IDAT alignment: each metadata entry corresponds to exactly one IDAT chunk,
  with the zlib header on the first and the Adler-32 trailer on the last;
- contiguous offsets, nonzero compressed and uncompressed sizes, row-aligned
  uncompressed sizes, and no group above the declared chunk size (or one row)
  plus a small fixed margin;
- a first-row filter of `None` or `Sub` for every chunk after the first;
- per-chunk inflate success, exact output sizes, and a combined Adler-32 that
  matches the trailer.

Any mismatch is rejected as `invalid or corrupt piBP metadata`; it is never
silently ignored.  `piBP` on an interlaced image is rejected because the
de-interlaced output no longer matches the chunk layout.

## Resource limits

Untrusted input is bounded so a malformed file cannot request an arbitrarily
large allocation.  Limits are per process and do not coordinate across
concurrent runs:

| Resource | Limit |
| --- | ---: |
| image width / height | 1,000,000 pixels each |
| raw pixel data | 512 MiB |
| filtered scanline data | 512 MiB + 1 MiB filter bytes |
| compressed IDAT data | 516 MiB |
| `piBP` target chunk size | 4 KiB–128 MiB |
| buffered PNG decode budget | 96 MiB combined input file + raw + filtered |
| input file | 1 GiB |
| ancillary metadata (excluding `fdAT`) | 128 MiB total, 16 MiB each |
| compressed APNG frame data | 512 MiB per frame, 512 MiB total |
| PNG chunks | 100,000 |
| `piBP` entries | 100,000 |
| APNG frames | 50,000 |
| one APNG frame | 256 MiB raw |
| APNG default image plus frames | 512 MiB raw |
| parallel piBP decode buffers | 128 MiB total (one oversized group uses one group-sized buffer) |
| encoder pipeline input | 128 MiB ring budget (an oversized one-row group falls back to one group-sized buffer) |

Rows cannot be split across independent chunks.  A one-row group may therefore
exceed the `-b` target and the 128 MiB block budget, up to the filtered scanline
limit above; `piBP` validation accepts that one-row exemption.  Multi-row
groups stay within the target plus the fixed merge margin.  Encoded chunk data
is limited to PNG's 2^31-1 byte maximum, and the writer rejects compressed IDAT
or APNG frame data that would exceed the reader's limits.  `piBP` stores
compressed and uncompressed group sizes as 32-bit fields; the writer checks
both bounds before emitting metadata.  An APNG frame's compressed payload is
accumulated across its `fdAT` chunks until the frame closes.  Payload bytes are
read directly into the frame vector without a separate chunk staging buffer;
capacity grows geometrically up to the compressed-frame limit, so a multi-chunk
frame can still transiently hold the vector's old and new storage during a
growth step.  Discarded ancillary chunks (and payloads of rejected IEND or
critical chunks) are CRC-checked and streamed without allocating a payload
buffer.

## I/O and safety

- The input is opened with `O_NOFOLLOW` on POSIX and the opened descriptor is
  checked with `fstat`, so a path swap cannot redirect it through a symlink.
- The input must be a regular file and is not followed through symlinks.
- Output paths that are symlinks or non-regular files are refused when checked
  before encoding.  The final atomic rename replaces the directory entry and
  never writes through a symlink destination; a path created or changed during
  encoding is still replaced, so the `-f` existence check is advisory under
  concurrent modification.
- The input file cannot be replaced by its own output.
- Output is written to a unique same-directory file created with
  `O_CREAT | O_EXCL` and owner-only mode `0600` on POSIX.  Candidate files are
  flushed and closed; only the selected candidate is synced and then atomically
  renamed into place (the losing candidates are deleted without syncing).  On
  Windows the replacement uses `MoveFileExW` with replace and write-through
  flags.
- The parent directory is synced best-effort on POSIX after a successful
  rename; Windows relies on `MOVEFILE_WRITE_THROUGH` and does not separately
  sync the directory entry.
- Temporary files are removed on handled failures.  A forced termination can
  still leave a same-directory temporary file behind.
- For file output, the writer emits IDAT chunks in order from a bounded
  in-flight group ring (or the one compressed chunk on the single-chunk path)
  through a 64 KiB stdio buffer and does not assemble the complete output file
  in memory.  The memory-output API instead retains the completed encoded
  image in a context-owned buffer.
- PNG reads (file, memory, or callback) keep their 64 KiB read buffer on the
  heap so library calls do not require a large caller/worker thread stack;
  musl's default 128 KiB thread stacks are supported.
- PNG CRCs and the zlib Adler-32 check detect corruption; they are not an
  authenticity or tamper-detection mechanism.

## Compatibility

- Output uses only standard PNG filter bytes 0–4 and one standard zlib stream.
- `piBP` is ancillary and private; standard decoders ignore it.  Removing it
  leaves a fully valid PNG.
- APNG frames are decoded and re-encoded; frame metadata is preserved.
- Experimental filter selectors still emit standard PNG filters; they only
  change how a row filter is chosen.
- When palette reduction is enabled (the CLI default; opt-in through
  `pibp_set_palette_reduction()` in the library), 8-bit truecolor images whose
  default image and APNG frames together use at most 256 distinct RGBA colors
  are converted losslessly to indexed PNGs.  The smallest palette bit depth
  that fits the color count is used, and transparency becomes `tRNS` palette
  entries.  Images with more colors, 16-bit images, and existing indexed
  images keep their input format.  Quantization and general bit-depth
  reduction are not implemented.
- In the default build (libdeflate enabled), non-interlaced single-chunk/
  `--cutoff` encoding and APNG frame compression use the one-shot libdeflate
  provider; non-default APNG frames are filtered and compressed in parallel
  with per-worker compressors while the writer emits `fcTL`/`fdAT` in order.
  Small buffered PNG decodes and `piBP` chunks use the one-shot provider
  (`piBP` through the bundled `include/pidb.h` parallel engine).  CRC-32 and
  Adler-32 updates use the highest-priority available checksum provider
  (libdeflate, ISA-L, the zlib-compatible provider, then the portable
  fallback); Adler-32 combine uses the zlib-compatible provider when enabled,
  otherwise the portable fallback.  The independent chunk encoder,
  `--interlace` single-stream encoding, and PNG decode when the buffered
  decode path is not selected use the selected streaming provider.  The zlib
  provider is selectable at build time: zlib-ng 2.3.3 compatibility API
  (default), upstream zlib 1.4 via FetchContent, or system zlib.  The optional
  ISA-L provider adds streaming and one-shot DEFLATE plus CRC-32/Adler-32
  updates at priority 75 (pibp levels 0..9 map to ISA-L levels 0..3).  In a
  zlib-only build all one-shot and streaming DEFLATE/checksum paths use that
  provider; in an ISA-L-only build ISA-L supplies one-shot, streaming, and
  checksum update paths; libdeflate alone supports only backend-only builds
  because it has no streaming compression/decompression operations.  Per-context
  custom allocators use zlib's per-stream `zalloc`/`zfree`, libdeflate's
  per-object allocator options, and explicit allocation of ISA-L state/level
  buffers; provider registry/initialization state remains process/system
  allocated.  The bundled `pidb` parallel decoder also uses system allocation
  internally.
- Row unfiltering is split into `src/unfilter.cpp` (dispatch),
  `src/unfilter_parallel.cpp` (strip wavefront and persistent strip workers),
  `src/unfilter_scalar.cpp` (portable fallback), `src/unfilter_x86.cpp`, and
  `src/unfilter_neon.cpp`.  The strip kernels take packed left and upper-left
  seed pixels so the wavefront shares the whole-row SIMD kernels.  On x86-64 it
  selects v1 SSE2, v2 SSSE3/SSE4.1 unrolled pixel kernels, v3 AVX2 (32-byte Up),
  and v4 AVX-512F/BW/VL (64-byte Up) at runtime; v2 uses SIMD prefix sums for
  Sub with 1-, 2-, and 4-byte pixels and 16-bit-lane kernels for 2-, 6-, and
  8-byte pixels (gray+alpha and 16-bit RGB/RGBA), while v3 and v4 reuse the
  sequential v2 Sub/Average/Paeth kernels.  Little-endian AArch64 uses NEON
  kernels for 3-/4-byte pixels and 16-byte Up.  The scalar fallback covers
  other formats and architectures with compile-time specializations for 1-,
  2-, 3-, 4-, 6-, and 8-byte pixels and branchless Paeth.  All paths produce
  identical output.  The `PIBP_FORCE_SCALAR` build option
  (`make FORCE_SCALAR=1`) disables the hardware paths.
- Forward filtering lives in `src/filter.cpp` (filter application and
  selection heuristics, sampling, row-group/APNG/Adam7 filtering, and backend
  dispatch), `src/filter_scalar.cpp` (portable Paeth and MinSum kernels),
  `src/filter_x86.cpp`, and `src/filter_neon.cpp`.  On x86-64,
  CPUID/`XGETBV` selects v1 SSE2 and v2
  SSSE3/SSE4.1 16-byte kernels, a v3 AVX2 32-byte kernel, and a v4
  AVX-512F/BW/VL 64-byte kernel at runtime; all four levels implement both
  Paeth forward filtering and the MinSum (MSAD) row-cost loop.  MinSum falls
  back to the scalar implementation when `maxFilter` is not 1 and no previous
  row is available.  Little-endian AArch64 uses 16-byte NEON kernels for both
  Paeth and MinSum.  Paeth compares clamped 8-bit distances so a whole row is
  processed in parallel with the scalar tie order.  Other architectures and
  big-endian AArch64 use the scalar implementation.  All paths produce
  identical output, and `PIBP_FORCE_SCALAR` disables the hardware kernels.
- Enabled provider compressor/decompressor/checksum CPU dispatch state and
  provider function tables (including the zlib-compatible and ISA-L dispatch
  globals) are warmed on the main thread during backend initialization before
  worker threads start; their dispatch globals are not safe for concurrent
  first use.  Backend selection, priorities, and provider registration remain
  private to the library.

## Limitations

- Interlaced input becomes progressive by default; `--interlace` writes Adam7
  output for testing.  Interlaced APNG input is de-interlaced and interlaced
  output re-interlaces every frame.
- Color reduction only maps an exact set of at most 256 RGBA colors; it does
  not quantize a larger color set.
- Independent chunks break some long-range matches at chunk boundaries, and
  non-final chunks pay a sync flush.  Larger `-b` values reduce that cost.
- `piBP` is only useful to `pibp`; other tools treat it as an unknown ancillary
  chunk.
