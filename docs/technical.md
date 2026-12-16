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
same filter strategy as the default image; `acTL` play count, `fcTL` rectangle,
delay, dispose, and blend metadata, and frame order are preserved.

Non-piBP IDAT is inflated and unfiltered incrementally as the chunks are read;
only a row block is held.  piBP input is buffered for parallel decoding and its
IDAT/`piBP` buffers are released before APNG frames.  Parallel piBP decoding is
delegated to the bundled single-header `include/pidb.h` library (compiled in
`src/pidb_impl.cpp`): each validated piBP entry becomes a `pidb_block`, and
pidb schedules the workers while an inflate callback uses libdeflate and
unfilters each group.  See [`pidb-integration.md`](pidb-integration.md).
Streamed APNG frames are decoded as soon as their last `fdAT` chunk ends, so
only one frame's compressed data is alive at a time.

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
- `Z_SYNC_FLUSH` at the end of every non-final chunk, followed by an empty
  fixed-Huffman final block.
- `Z_FINISH` for the final chunk.
- One big-endian Adler-32 trailer over the concatenated filtered bytes.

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
  header/trailer sizes, and a chunk size within the supported range;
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
| compressed IDAT data | 512 MiB |
| input file | 1 GiB |
| ancillary metadata (excluding `fdAT`) | 128 MiB total, 16 MiB each |
| compressed APNG frame data | 512 MiB per frame, 512 MiB total |
| PNG chunks | 100,000 |
| `piBP` entries | 100,000 |
| APNG frames | 50,000 |
| one APNG frame | 256 MiB raw |
| APNG default image plus frames | 512 MiB raw |
| parallel piBP decode buffers | 128 MiB total |
| encoder wave input | 128 MiB per wave |

Rows cannot be split across independent chunks.  A one-row group may therefore
exceed the `-b` target and the 128 MiB block budget, up to the filtered scanline
limit above; `piBP` validation accepts that one-row exemption.  Multi-row
groups stay within the target plus the fixed merge margin.  Encoded chunk data
is limited to PNG's 2^31-1 byte maximum, and the writer rejects compressed IDAT
or APNG frame data that would exceed the reader's limits.  `piBP` stores
compressed and uncompressed group sizes as 32-bit fields; the writer checks
both bounds before emitting metadata.

## I/O and safety

- The input is opened with `O_NOFOLLOW` on POSIX and the opened descriptor is
  checked with `fstat`, so a path swap cannot redirect it through a symlink.
- The input must be a regular file and is not followed through symlinks.
- Output paths that are symlinks or non-regular files are refused.
- The input file cannot be replaced by its own output.
- Output is written to a unique same-directory file created with
  `O_CREAT | O_EXCL`, synced, then atomically renamed into place.  On Windows
  the replacement uses `MoveFileExW` with replace and write-through flags.
- The parent directory is synced on POSIX after a successful rename; Windows
  relies on `MOVEFILE_WRITE_THROUGH` and does not separately sync the directory
  entry.
- Temporary files are removed on handled failures.  A forced termination can
  still leave a same-directory temporary file behind.
- The writer streams IDAT data and never buffers the complete compressed image.
- PNG CRCs and the zlib Adler-32 check detect corruption; they are not an
  authenticity or tamper-detection mechanism.

## Compatibility

- Output uses only standard PNG filter bytes 0–4 and one standard zlib stream.
- `piBP` is ancillary and private; standard decoders ignore it.  Removing it
  leaves a fully valid PNG.
- APNG frames are decoded and re-encoded; frame metadata is preserved.
- Experimental filter selectors still emit standard PNG filters; they only
  change how a row filter is chosen.
- 8-bit truecolor images whose default image and APNG frames together use at
  most 256 distinct RGBA colors are converted losslessly to indexed PNGs.  The
  smallest palette bit depth that fits the color count is used, and
  transparency becomes `tRNS` palette entries.  Images with more colors,
  16-bit images, and existing indexed images keep their input format.
  Quantization and general bit-depth reduction are not implemented.
- Single-chunk/`--cutoff` encoding and APNG frame compression use libdeflate
  raw DEFLATE; `piBP` chunks are decompressed with libdeflate by the bundled
  `include/pidb.h` parallel engine, and CRC-32/Adler-32 use libdeflate's
  checksum routines.  The independent chunk encoder and streaming PNG decode
  use zlib-ng's streaming API.
- Row unfiltering uses SSE2/AVX2 on x86-64 and NEON on little-endian AArch64
  for 8-bit 3- and 4-byte pixels; the scalar fallback covers other formats and
  architectures, with compile-time specializations for 1-, 2-, 3-, and 4-byte
  pixels.  All paths produce identical output.  The `PIBP_FORCE_SCALAR`
  build option (`make FORCE_SCALAR=1`) disables the SIMD paths.
- libdeflate's decompressor and checksum CPU dispatch and zlib-ng's function
  table are warmed on the main thread before worker threads start; their
  dispatch globals are not safe for concurrent first use.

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
