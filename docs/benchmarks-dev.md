# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.7.2, zlib-ng 2.3.3, libdeflate 1.26, five measured runs with
the best wall time, level 6, `--filter auto`, and `-p 0` (12 logical CPUs)
unless stated otherwise.  The test images are the 4130x3024 RGB photograph and
its square crops described in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 160.15 | 161.29 | 234.0 | 19.801 | 1.892 |
| -b 64 | 158.79 | 160.26 | 236.0 | 18.216 | 2.057 |
| -b 128 | 157.72 | 165.32 | 237.6 | 17.366 | 2.157 |
| -b 256 | 158.54 | 167.22 | 236.3 | 17.050 | 2.198 |
| -b 512 | 157.70 | 166.50 | 237.6 | 16.850 | 2.224 |
| -b 1024 | 170.37 | 177.65 | 219.9 | 16.752 | 2.237 |
| -b 2048 | 179.12 | 179.37 | 209.2 | 16.731 | 2.239 |
| -b 4096 | 184.61 | 187.52 | 203.0 | 16.706 | 2.243 |

Speed is nearly flat up to 512 KiB, while ratio still improves with larger
chunks.  128 KiB is within 3% of the fastest measured time here and produces
3.0% more output than 512 KiB (17.366 vs 16.850 MB).  512 KiB to 1 MiB are
worth using when ratio matters more than throughput.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 6.50 | 7.06 | 121.0 | 0.331 | 2.377 |
| -b 64 | 7.71 | 7.98 | 102.0 | 0.321 | 2.453 |
| -b 128 | 8.40 | 8.81 | 93.6 | 0.314 | 2.502 |
| -b 256 | 11.02 | 11.43 | 71.4 | 0.311 | 2.527 |
| -b 512 | 16.23 | 17.21 | 48.4 | 0.310 | 2.533 |
| -b 1024 | 15.22 | 15.56 | 51.7 | 0.295 | 2.669 |
| -b 2048 | 15.40 | 15.94 | 51.1 | 0.295 | 2.669 |
| -b 4096 | 15.17 | 15.28 | 51.8 | 0.295 | 2.669 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 48.4 MB/s.  128 KiB keeps all cores busy and produces about 1.3% more
output than 512 KiB (0.314 vs 0.310 MB).  32 KiB is faster at 6.50 ms
but produces 5.4% more output.  At 1 MiB and larger the image fits in one
libdeflate stream, which is faster and smaller than the multi-chunk path.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 21.01 | 21.27 | 149.7 | 1.478 | 2.128 |
| -b 64 | 20.84 | 21.90 | 150.9 | 1.405 | 2.238 |
| -b 128 | 20.70 | 21.20 | 152.0 | 1.361 | 2.312 |
| -b 256 | 19.93 | 20.89 | 157.9 | 1.344 | 2.341 |
| -b 512 | 22.74 | 23.29 | 138.3 | 1.333 | 2.360 |
| -b 1024 | 31.45 | 32.62 | 100.0 | 1.326 | 2.372 |
| -b 2048 | 46.69 | 49.02 | 67.4 | 1.324 | 2.376 |
| -b 4096 | 52.43 | 53.53 | 60.0 | 1.244 | 2.529 |

128 KiB is 9.0% faster than 512 KiB while 1 MiB takes 52% longer, with 2.1% and
2.6% more output respectively.  At 4 MiB the whole image fits in one libdeflate
stream, which is smaller than any multi-chunk size.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 63.39 | 64.03 | 198.5 | 6.931 | 1.815 |
| -b 64 | 64.59 | 66.65 | 194.8 | 6.572 | 1.914 |
| -b 128 | 63.76 | 64.77 | 197.3 | 6.411 | 1.963 |
| -b 256 | 64.25 | 69.95 | 195.9 | 6.318 | 1.992 |
| -b 512 | 66.61 | 68.89 | 188.9 | 6.283 | 2.003 |
| -b 1024 | 63.68 | 64.59 | 197.6 | 6.261 | 2.010 |
| -b 2048 | 75.04 | 79.30 | 167.7 | 6.251 | 2.013 |
| -b 4096 | 104.26 | 107.38 | 120.7 | 6.246 | 2.015 |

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
| 128x128 | 0.049 | 1.95 | 2.03 | 2.02 | 0.97x |
| 256x256 | 0.197 | 5.79 | 9.18 | 4.35 | 1.33x |
| 512x512 | 0.786 | 15.20 | 21.41 | 6.77 | 2.25x |
| 1024x1024 | 3.146 | 54.28 | 62.14 | 20.17 | 2.69x |
| 2048x2048 | 12.583 | 191.81 | 207.41 | 62.39 | 3.07x |

At 128x128 the one-shot and chunked paths are within noise (the chunked auto
time is slightly slower here).  By 256x256 the chunked auto path is 1.33x
faster, and the advantage grows to 2.2–3.1x for the larger crops.  The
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
| default multi-chunk | 15.63 s | 83.46 s | 274.9 | 808.399 | 5.314 | 847.5 |
| forced single stream | 38.63 s | 58.15 s | 111.2 | 797.358 | 5.388 | 843.6 |
| `piBP` decode | 13.01 s | 83.69 s | 330.1 | 808.399 | 5.314 | 845.6 |

The forced single stream is 2.47x slower in wall time than the parallel
default but uses 30.3% less CPU and produces 1.37% smaller output overall.
Per file, single-stream output was smaller on 423 files, identical on 28, and
larger on 118:

| Raw size | Files | Default ms | Single ms | Single/default | Output vs default |
| --- | ---: | ---: | ---: | ---: | ---: |
| <1 MB | 102 | 789 | 976 | 1.24x | -0.513% |
| 1-5 MB | 131 | 2,104 | 4,030 | 1.91x | -0.816% |
| 5-20 MB | 294 | 7,664 | 19,016 | 2.48x | -1.536% |
| 20+ MB | 42 | 5,072 | 14,605 | 2.88x | -1.551% |
| **Total** | **569** | **15,630** | **38,627** | **2.47x** | **-1.366%** |

The `piBP` decode path was 16.7% faster end-to-end than encoding the original
PNG, with about 0.3% more CPU and identical output.  The peak RSS values are set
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
| libdeflate | 18.16 s | 115.94 s | 726.6 | 113.8 | 1151.521 | 11.459 | 847.2 |

Parallel frame encoding with per-worker libdeflate compressors reduces the
13.19 GB of frame work to 18.16 s wall time (6.4 cores average) while leaving
the output size unchanged.  Peak RSS is dominated by the largest animation's
decoded frames and the concurrent frame-encoding work buffers.  The 100+ MB
files account for roughly half of the wall time:

| Raw size | Files | Wall s | Output MB |
| --- | ---: | ---: | ---: |
| <1 MB | 6 | 0.02 | 0.585 |
| 1-10 MB | 31 | 0.48 | 24.620 |
| 10-100 MB | 105 | 9.16 | 640.218 |
| 100+ MB | 39 | 8.50 | 486.097 |
| **Total** | **181** | **18.16** | **1151.521** |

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
detailed regions.  The auto path was 0.8 ms slower than `--filter sub` per file
at the median, 1.3 ms at the mean, and 14.7 ms in the worst case.
Images below 64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 569-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 808.399 | — | — | — | 15.6 s | 1.00x |
| bigrams | 803.656 | -0.587% | 299 | 267 | 19.3 s | 1.23x |
| bigent | 816.622 | +1.017% | 341 | 227 | 23.1 s | 1.48x |
| entropy | 828.658 | +2.506% | 326 | 234 | 18.2 s | 1.17x |
| brute | 801.504 | -0.853% | 342 | 223 | 36.2 s | 2.32x |

The "files smaller/larger" counts are over the 569 images; files with identical
sizes are omitted from those two columns.  `brute` reduces total output the
most on this sample, by 0.85%, at 2.32x total encoding time.  `bigrams` gives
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
| `fast` | `0,13` | 797.357 | +0.388% | 35.2 s |
| `good` | `0,8,9,13` | 794.619 | +0.044% | 82.1 s |
| `all` | `0-13` | 794.273 | — | 185.2 s |

`fast` uses only two full encodes; `good` reaches within 0.044% of all fourteen
strategies with four, saving 2.74 MB over `fast` while taking 47.0 s longer.
`brute` is part of `good`
because it is the strongest of the four opt-in strategies on this sample,
though it costs 2.32x `auto` by itself.

## Retained extra selectors

Numbers 10–13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 569-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.384% | +3.187% | 2.68 s | 81.91 s |
| 11 | `conditionalentropy` | +0.444% | +3.651% | 5.25 s | 159.53 s |
| 12 | `lz77` | +0.301% | +0.860% | 5.24 s | 157.94 s |
| 13 | `lz77entropy` | +0.024% | +0.753% | 6.59 s | 187.47 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
569-file sample `brute` is slightly closer (+0.674%) than `lz77entropy`
(+0.753%), which is second.  The other extras are cheaper but lose more size;
none replaces `auto` for the default.

## Allocator

Static musl builds were made with Clang 23.1.7 and an x86_64-linux-musl cross
sysroot, with and without mimalloc.  Five runs were measured; the table shows
the best wall time and peak RSS from `wait4`.  The decode row decodes a
303-chunk `piBP` file (17.37 MB) at 12 threads without re-encoding.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 150.9 | 149.4 | 1.01x | 72.5 | 91.2 |
| medium auto | 50.9 | 47.4 | 1.07x | 25.1 | 45.2 |
| crop1024 auto | 20.7 | 19.0 | 1.09x | 13.8 | 19.2 |
| small auto (128x128) | 1.5 | 1.3 | 1.15x | 13.8 | 13.8 |
| large sub, `-p 1` | 625.4 | 600.7 | 1.04x | 51.0 | 55.2 |
| decode `piBP`, `-p 12` | 14.49 | 11.02 | 1.31x | 56.3 | 83.2 |

Mimalloc helps most on parallel decoding (1.31x), the smallest image (1.15x),
1024x1024 encoding (1.09x), medium-image encoding (1.07x), single-thread Sub
compression (1.04x), and large-image encoding (1.01x).  It adds up to roughly
20 MiB peak RSS on the encoder workloads and 27 MiB on parallel decode.  On
glibc the same comparison gave 0.96–1.13x (large auto 157.4 to 155.3 ms,
decode 11.39 to 11.02 ms, crop1024 19.8 to 20.3 ms), so the built-in allocator
is fine there.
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
