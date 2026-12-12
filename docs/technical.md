# Technical notes

## PNG and APNG handling

`pibp` reads the default image from `IDAT`, validates the chunk structure,
inflates and unfilters it, then writes a new `IDAT` sequence.  Ancillary chunk
preservation follows the PNG safe-to-copy bit (the case of the fourth type
letter): safe-to-copy chunks keep their original before/after-IDAT positions.
Unsafe-to-copy chunks are dropped, because they may depend on the original
encoding; the exceptions are `tRNS` and the APNG animation chunks (`acTL`,
`fcTL`, `fdAT`), whose semantics pibp interprets.  `--keep-safe` additionally
retains the standard color chunks `cHRM`, `gAMA`, `iCCP`, `sBIT`, `sRGB`, and
`cICP`: they describe the decoded samples, which pibp preserves exactly, so
they remain valid after re-encoding.  Private unsafe chunks and `dSIG` are
still dropped.  APNG chunks are preserved
byte-for-byte; only the default image is re-encoded, so animation frames retain
their original compressed data.

Adam7 interlaced input is de-interlaced into a progressive raster and written
back as a non-interlaced image.  Interlaced APNG is rejected: de-interlacing the
default image would make the animation frames inconsistent.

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
- a chunk count between 2 and 262,144, matching the payload length;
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
large allocation:

| Resource | Limit |
| --- | ---: |
| image width / height | 1,000,000 pixels each |
| raw pixel data | 512 MiB |
| filtered scanline data | 512 MiB + 1 MiB filter bytes |
| compressed IDAT data | 512 MiB |
| input file | 1 GiB |
| ancillary chunks | 256 MiB total, 64 MiB each |
| PNG chunks | 1,000,000 |
| `piBP` entries | 262,144 |

## I/O and safety

- The input must be a regular file and is not followed through symlinks.
- Output paths that are symlinks or non-regular files are refused.
- The input file cannot be replaced by its own output.
- Output is written to a unique same-directory file created with
  `O_CREAT | O_EXCL`, then atomically renamed into place.
- The writer streams IDAT data and never buffers the complete compressed image.

## Compatibility

- Output uses only standard PNG filter bytes 0–4 and one standard zlib stream.
- `piBP` is ancillary and private; standard decoders ignore it.  Removing it
  leaves a fully valid PNG.
- APNG frames are preserved; the default image is re-encoded.
- Experimental filter selectors still emit standard PNG filters; they only
  change how a row filter is chosen.
- Palette and bit-depth reduction are not implemented, so the color type and
  bit depth are preserved.

## Limitations

- Interlaced input becomes progressive; interlaced APNG is rejected.
- Palette and bit-depth reduction are not implemented.
- Independent chunks break some long-range matches at chunk boundaries, and
  non-final chunks pay a sync flush.  Larger `-b` values reduce that cost.
- `piBP` is only useful to `pibp`; other tools treat it as an unknown ancillary
  chunk.
