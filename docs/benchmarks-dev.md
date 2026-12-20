# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.7.1, zlib-ng 2.3.3, libdeflate 1.26, five measured runs with
the best wall time, level 6, `--filter auto`, and `-p 0` (12 logical CPUs)
unless stated otherwise.  The test images are the 4130x3024 RGB photograph and
its square crops described in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 154.43 | 160.70 | 242.6 | 19.801 | 1.892 |
| -b 64 | 157.80 | 161.22 | 237.4 | 18.216 | 2.057 |
| -b 128 | 159.28 | 164.65 | 235.2 | 17.366 | 2.157 |
| -b 256 | 158.29 | 167.47 | 236.7 | 17.050 | 2.198 |
| -b 512 | 164.78 | 167.24 | 227.4 | 16.850 | 2.224 |
| -b 1024 | 164.78 | 175.01 | 227.4 | 16.752 | 2.237 |
| -b 2048 | 176.32 | 177.21 | 212.5 | 16.731 | 2.239 |
| -b 4096 | 184.59 | 189.84 | 203.0 | 16.706 | 2.243 |

Speed is nearly flat up to 512 KiB, while ratio still improves with larger
chunks.  128 KiB is within 3% of the fastest measured time here and produces
3.0% more output than 512 KiB (17.366 vs 16.850 MB).  512 KiB to 1 MiB are
worth using when ratio matters more than throughput.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 6.70 | 6.75 | 117.4 | 0.331 | 2.377 |
| -b 64 | 7.06 | 7.17 | 111.5 | 0.321 | 2.453 |
| -b 128 | 7.67 | 8.08 | 102.6 | 0.314 | 2.502 |
| -b 256 | 10.86 | 10.89 | 72.4 | 0.311 | 2.527 |
| -b 512 | 16.63 | 17.20 | 47.3 | 0.310 | 2.533 |
| -b 1024 | 15.47 | 15.50 | 50.8 | 0.295 | 2.669 |
| -b 2048 | 14.92 | 15.07 | 52.7 | 0.295 | 2.669 |
| -b 4096 | 15.01 | 15.34 | 52.4 | 0.295 | 2.669 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 47.3 MB/s.  128 KiB keeps all cores busy and produces about 1.3% more
output than 512 KiB (0.314 vs 0.310 MB).  32 KiB is slightly faster at 6.70 ms
but produces 5.4% more output.  At 1 MiB and larger the image fits in one
libdeflate stream, which is faster and smaller than the multi-chunk path.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 19.76 | 21.09 | 159.2 | 1.478 | 2.128 |
| -b 64 | 22.18 | 22.59 | 141.8 | 1.405 | 2.238 |
| -b 128 | 20.70 | 20.95 | 151.9 | 1.361 | 2.312 |
| -b 256 | 20.75 | 21.66 | 151.6 | 1.344 | 2.341 |
| -b 512 | 22.03 | 23.00 | 142.8 | 1.333 | 2.360 |
| -b 1024 | 31.75 | 32.91 | 99.1 | 1.326 | 2.372 |
| -b 2048 | 47.84 | 47.86 | 65.8 | 1.324 | 2.376 |
| -b 4096 | 52.43 | 53.64 | 60.0 | 1.244 | 2.529 |

128 KiB is 6.0% faster than 512 KiB and 53% faster than 1 MiB, with 2.1% and
2.6% more output respectively.  At 4 MiB the whole image fits in one libdeflate
stream, which is smaller than any multi-chunk size.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 61.77 | 63.58 | 203.7 | 6.931 | 1.815 |
| -b 64 | 63.97 | 64.23 | 196.7 | 6.572 | 1.914 |
| -b 128 | 64.57 | 65.59 | 194.9 | 6.411 | 1.963 |
| -b 256 | 66.07 | 66.72 | 190.4 | 6.318 | 1.992 |
| -b 512 | 67.41 | 69.52 | 186.7 | 6.283 | 2.003 |
| -b 1024 | 66.35 | 69.07 | 189.6 | 6.261 | 2.010 |
| -b 2048 | 76.00 | 77.05 | 165.6 | 6.251 | 2.013 |
| -b 4096 | 104.80 | 106.73 | 120.1 | 6.246 | 2.015 |

The default is **128 KiB**.  It keeps medium images parallel and is within
about 1–2% of the 512 KiB output on the 512–2048 crops, at a cost of about 3%
on the large detailed photograph.  Use a larger `-b` when ratio matters more
than throughput.

## Single-shot cutoff

Comparison of one compressed chunk (`--cutoff 131072`, single-threaded) with
the chunked path (`-b 64 --cutoff 0`) for square crops.  The chunked path uses
12 threads for the automatic case.

| Image | Raw MB | One-shot ms | Chunked 1T ms | Chunked auto ms | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| 128x128 | 0.049 | 1.99 | 1.96 | 2.02 | 0.99x |
| 256x256 | 0.197 | 5.79 | 9.22 | 4.07 | 1.42x |
| 512x512 | 0.786 | 15.31 | 21.61 | 7.23 | 2.12x |
| 1024x1024 | 3.146 | 52.06 | 60.93 | 20.03 | 2.60x |
| 2048x2048 | 12.583 | 188.68 | 205.22 | 60.59 | 3.11x |

At 128x128 the one-shot and chunked paths are within noise (the chunked auto
time is slightly slower here).  By 256x256 the chunked auto path is 1.42x
faster, and the advantage grows to 2.1–3.1x for the larger crops.  The
one-shot libdeflate stream also produces 3.9% to 11.5% smaller output on the
256–2048 crops, so the default cutoff is a speed choice; it remains **128 KiB**
of filtered data, matching the default chunk size.

## Compression backends

libdeflate handles the complete-stream paths: forced single-stream encoding,
APNG frames, `piBP` chunk decompression, buffered small-image PNG decode, and
CRC-32/Adler-32.  zlib-ng provides the streaming API used by the
independent-chunk encoder, `--interlace` single-stream encoding, and streaming
PNG decode.  Parallel `piBP` decoding uses the bundled `include/pidb.h` engine
(`src/pidb_impl.cpp`); see [`pidb-integration.md`](pidb-integration.md).

Measured on the 569-file sample (4.30 GB raw; all 569 files encoded) with
`-b 128 -p 0 -l 6`, best of two runs per file.  Times are the sum of per-file
wall time; CPU is child user+sys time; RSS is the per-process peak.
Single-stream numbers use `--cutoff 131072`; the `piBP` row runs pibp on
multi-chunk output so the parallel decoder is used.

| Mode | Wall | CPU | MB/s wall | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| default multi-chunk | 16.30 s | 85.06 s | 263.5 | 808.399 | 5.314 | 845.1 |
| forced single stream | 39.31 s | 60.25 s | 109.3 | 797.358 | 5.388 | 841.7 |
| `piBP` decode | 13.93 s | 85.61 s | 308.3 | 808.399 | 5.314 | 845.8 |

The forced single stream is 2.41x slower in wall time than the parallel
default but uses 29.2% less CPU and produces 1.37% smaller output overall.
Per file, single-stream output was smaller on 423 files, identical on 28, and
larger on 118:

| Raw size | Files | Default ms | Single ms | Single/default | Output vs default |
| --- | ---: | ---: | ---: | ---: | ---: |
| <1 MB | 102 | 893 | 1,102 | 1.23x | -0.513% |
| 1-5 MB | 131 | 2,245 | 4,139 | 1.84x | -0.816% |
| 5-20 MB | 294 | 7,877 | 19,278 | 2.45x | -1.536% |
| 20+ MB | 42 | 5,286 | 14,793 | 2.80x | -1.551% |
| **Total** | **569** | **16,301** | **39,312** | **2.41x** | **-1.366%** |

The `piBP` decode path was 14.5% faster end-to-end than encoding the original
PNG, with about 0.6% more CPU and identical output.  The peak RSS values are set
by a 4K multi-frame APNG whose decoded frames coexist with parallel frame
decode/encode work buffers.

### APNG files

The 569-file sample contains 25 APNG files, so all 186 local APNG files were
also measured separately: 186 files, 17.82 GB of raw pixels including frames
and 10,837 non-default animation frames.  Five files were rejected: four
exceed the 512 MiB raw APNG budget and one has an invalid `tRNS` chunk.  The
181 successful files total 13.19 GB raw (0.73 GB default image, 12.47 GB frame
data) and 9,810 frames.

Measured with `-b 128 -p 0 -l 6`, best of two runs per file:

| Backend | Wall | CPU | MB/s wall | MB/s CPU | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| libdeflate | 19.65 s | 120.94 s | 671.7 | 109.1 | 1151.521 | 11.459 | 845.3 |

Parallel frame encoding with per-worker libdeflate compressors reduces the
13.19 GB of frame work to 19.65 s wall time (6.2 cores average) while leaving
the output size unchanged.  Peak RSS is dominated by the largest animation's
decoded frames and the concurrent frame-encoding work buffers.  The 100+ MB
files account for roughly half of the wall time:

| Raw size | Files | Wall s | Output MB |
| --- | ---: | ---: | ---: |
| <1 MB | 6 | 0.03 | 0.585 |
| 1-10 MB | 31 | 0.50 | 24.620 |
| 10-100 MB | 105 | 9.41 | 640.218 |
| 100+ MB | 39 | 9.71 | 486.097 |
| **Total** | **181** | **19.65** | **1151.521** |

## Filter search

The automatic filter mode samples boundary rows from chunks spread across the
image plus a few contiguous blocks, compresses the sample with each candidate
strategy, and applies the smallest result to the whole image.  The candidates
are the six fast strategies: None, Sub, Up, Average, Paeth, and MinSum
(`5` in oxipng filter numbering).
The sample is capped at 256 KiB, and the sample compression level is capped at
6, 5, or 4 for images above 16 MiB or 64 MiB of filtered data.  A full six-way
trial would be too expensive on large images.

A 569-file sample was drawn deterministically from a snapshot of a local
PNG/APNG collection (4,581 candidates, 34.55 GB raw) using the 4 GiB raw target
in `make-png-corpus.py`.  The sample totals 4.30 GB of raw pixel data and
includes 25 APNG files and 19 files below 64 KiB raw.  All 569 files encoded
correctly.

Output sizes are deterministic; timings used the best of two runs for `auto`
and `sub` and one run for the other strategies.  The selected strategies were:

| Strategy | Files |
| --- | ---: |
| None | 181 |
| MinSum | 180 |
| Up | 56 |
| Paeth | 91 |
| Sub | 45 |
| Average | 16 |

Compared with always using Sub:

- median output-size improvement: **9.9%**
- mean improvement: 10.6%
- best case: 1.83x smaller
- worst case: 13.2% larger (14 of 569 files were worse than Sub)

The search matched the best of the six fixed/heuristic strategies on 352 of the
569 files.  The remaining differences were usually small; sample-based selection
is not a global optimum, particularly when an image mixes large flat areas with
detailed regions.  The auto path was 0.9 ms slower than `--filter sub` per file
at the median, 2.1 ms at the mean, and 18.9 ms in the worst case.
Images below 64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 569-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 808.399 | — | — | — | 16.3 s | 1.00x |
| bigrams | 803.656 | -0.587% | 299 | 267 | 19.4 s | 1.19x |
| bigent | 816.622 | +1.017% | 341 | 227 | 23.4 s | 1.44x |
| entropy | 828.658 | +2.506% | 326 | 234 | 18.4 s | 1.13x |
| brute | 801.504 | -0.853% | 342 | 223 | 35.6 s | 2.18x |

The "files smaller/larger" counts are over the 569 images; files with identical
sizes are omitted from those two columns.  `brute` reduces total output the
most on this sample, by 0.85%, at 2.18x total encoding time.  `bigrams` gives
a smaller gain at lower cost, while `bigent` and `entropy` are larger than
`auto` overall (+1.02% and +2.51%).  `auto` remains the default because its
sample-based search is much cheaper than a full encode per candidate.

`--filter` accepts the same strategy numbers as oxipng (`0`–`9`) and accepts a
list such as `--filter 0,1,6-9`.  A list fully encodes every candidate and keeps
the smallest output, so unlike a single greedy `brute` run it is never larger
than any listed strategy; the cost is one full encode per candidate.

`all` expands to `0-13` and includes the four pibp extras.  Two shorter presets
are available: `fast` is `0,13` (`none`, `lz77entropy`) and `good` is
`0,8,9,13` (`none`, `bigent`, `brute`, `lz77entropy`).

On the same 569-file sample (4.30 GB raw), measured in one run with
`-b 128 -p 0 -l 6`:

| Preset | Filters | Total output MB | vs all 14 | Wall time |
| --- | --- | ---: | ---: | ---: |
| `fast` | `0,13` | 797.357 | +0.388% | 35.4 s |
| `good` | `0,8,9,13` | 794.619 | +0.044% | 82.4 s |
| `all` | `0-13` | 794.273 | — | 184.8 s |

`fast` uses only two full encodes; `good` reaches within 0.044% of all fourteen
strategies with four, saving 2.74 MB over `fast` while taking 47.0 s longer.
`brute` is part of `good`
because it is the strongest of the four opt-in strategies on this sample,
though it costs 2.18x `auto` by itself.

## Retained extra selectors

Numbers 10–13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 569-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.384% | +3.187% | 2.69 s | 84.55 s |
| 11 | `conditionalentropy` | +0.444% | +3.651% | 5.37 s | 162.70 s |
| 12 | `lz77` | +0.301% | +0.860% | 5.23 s | 159.30 s |
| 13 | `lz77entropy` | +0.024% | +0.753% | 6.50 s | 189.00 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
569-file sample `brute` is slightly closer (+0.674%) than `lz77entropy`
(+0.753%), which is second.  The other extras are cheaper but lose more size;
none replaces `auto` for the default.

## Allocator

Static musl builds were made with Clang 23.1.7, the system musl sysroot, and a
static libc++, with and without mimalloc.  Five runs were measured; the table
shows the best wall time and peak RSS from `wait4`.  The decode row decodes a
303-chunk `piBP` file (17.37 MB) at 12 threads without re-encoding.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 154.4 | 147.2 | 1.05x | 51.0 | 55.3 |
| medium auto | 50.6 | 49.1 | 1.03x | 21.3 | 27.3 |
| crop1024 auto | 20.5 | 19.3 | 1.06x | 12.4 | 19.3 |
| small auto (128x128) | 1.6 | 1.5 | 1.08x | 8.0 | 8.0 |
| large sub, `-p 1` | 626.5 | 605.4 | 1.03x | 51.1 | 55.3 |
| decode `piBP`, `-p 12` | 16.00 | 12.84 | 1.25x | 56.5 | 111.2 |

Mimalloc helps most on parallel decoding (1.25x), the smallest image (1.08x),
1024x1024 encoding (1.06x), large-image encoding (1.05x), medium-image
encoding (1.03x), and single-thread Sub compression (1.03x).  It adds about
4–7 MiB peak RSS on the encoder workloads and 55 MiB on parallel decode.  On glibc the same
comparison gave 0.91–1.04x (large auto 160.2 to 153.6 ms, decode 12.91 to
12.79 ms, crop1024 21.0 to 21.6 ms), so the built-in allocator is fine there.
`make musl` enables mimalloc by default; `MUSL_MIMALLOC=0` disables it.

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```

The filter and allocator measurements used the same binary with
`-p 0 --filter auto` (or `sub`) and `-f`.
