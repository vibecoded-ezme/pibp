# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.6.0, zlib-ng 2.3.3, libdeflate 1.26, five measured runs with the best wall time,
level 6, `--filter auto`, and `-p 0` (12 logical CPUs) unless stated otherwise.
The test images are the 4130x3024 RGB photograph and its square crops described
in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 183.44 | 189.25 | 204.2 | 19.801 | 1.892 |
| -b 64 | 184.70 | 190.90 | 202.9 | 18.216 | 2.057 |
| -b 128 | 182.61 | 195.25 | 205.2 | 17.366 | 2.157 |
| -b 256 | 183.89 | 196.23 | 203.8 | 17.050 | 2.198 |
| -b 512 | 183.13 | 187.27 | 204.6 | 16.850 | 2.224 |
| -b 1024 | 188.43 | 197.33 | 198.8 | 16.752 | 2.237 |
| -b 2048 | 203.09 | 207.34 | 184.5 | 16.731 | 2.239 |
| -b 4096 | 210.85 | 212.58 | 177.7 | 16.706 | 2.243 |

Speed is nearly flat up to 1 MiB, while ratio still improves with larger
chunks.  128 KiB is slightly faster than 512 KiB (0.3%) and its ratio is 3.0%
lower on this detailed photograph; 512 KiB to 1 MiB are worth using when ratio
matters.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 7.30 | 8.21 | 107.8 | 0.331 | 2.377 |
| -b 64 | 7.78 | 8.47 | 101.1 | 0.321 | 2.453 |
| -b 128 | 9.14 | 9.52 | 86.0 | 0.314 | 2.502 |
| -b 256 | 12.11 | 12.76 | 65.0 | 0.311 | 2.527 |
| -b 512 | 18.32 | 18.67 | 42.9 | 0.310 | 2.533 |
| -b 1024 | 16.49 | 16.88 | 47.7 | 0.295 | 2.669 |
| -b 2048 | 15.83 | 16.66 | 49.7 | 0.295 | 2.669 |
| -b 4096 | 16.04 | 16.22 | 49.0 | 0.295 | 2.669 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 42.9 MB/s.  128 KiB keeps all cores busy and is within 1.2% of the
512 KiB ratio; 32 KiB is faster at 7.3 ms but produces 5.4% more output.  At
1 MiB and larger the image fits in one libdeflate stream, which is faster and
smaller than the multi-chunk path.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 22.55 | 23.21 | 139.5 | 1.478 | 2.128 |
| -b 64 | 23.17 | 24.70 | 135.8 | 1.405 | 2.238 |
| -b 128 | 22.74 | 23.97 | 138.4 | 1.361 | 2.312 |
| -b 256 | 23.78 | 25.03 | 132.3 | 1.344 | 2.341 |
| -b 512 | 26.18 | 27.66 | 120.1 | 1.333 | 2.360 |
| -b 1024 | 35.49 | 36.27 | 88.6 | 1.326 | 2.372 |
| -b 2048 | 50.03 | 50.41 | 62.9 | 1.324 | 2.376 |
| -b 4096 | 55.26 | 57.46 | 56.9 | 1.244 | 2.529 |

128 KiB is 15% faster than 512 KiB and 56% faster than 1 MiB, at 2.0% and
2.5% lower ratio respectively.  At 4 MiB the whole image fits in one
libdeflate stream, which is smaller than any multi-chunk size.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 77.48 | 78.39 | 162.4 | 6.931 | 1.815 |
| -b 64 | 78.09 | 78.24 | 161.1 | 6.572 | 1.914 |
| -b 128 | 79.53 | 81.36 | 158.2 | 6.411 | 1.963 |
| -b 256 | 79.70 | 82.15 | 157.9 | 6.318 | 1.992 |
| -b 512 | 77.34 | 83.69 | 162.7 | 6.283 | 2.003 |
| -b 1024 | 79.32 | 81.20 | 158.6 | 6.261 | 2.010 |
| -b 2048 | 92.03 | 93.11 | 136.7 | 6.251 | 2.013 |
| -b 4096 | 119.72 | 120.52 | 105.1 | 6.246 | 2.015 |

The default is **128 KiB**.  It keeps medium images parallel and is within
1–2% of the 512 KiB ratio on them, at a cost of about 2–3% on the large
detailed photograph.  Use a larger `-b` when ratio matters more than
throughput.

## Single-shot cutoff

Comparison of one compressed chunk (`--cutoff 131072`, single-threaded) with
the chunked path (`-b 64 --cutoff 0`) for square crops.  The chunked path uses
12 threads for the automatic case.

| Image | Raw MB | One-shot ms | Chunked 1T ms | Chunked auto ms | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| 128x128 | 0.049 | 2.23 | 2.15 | 2.18 | 1.02x |
| 256x256 | 0.197 | 6.74 | 9.96 | 4.63 | 1.46x |
| 512x512 | 0.786 | 16.23 | 23.46 | 7.45 | 2.18x |
| 1024x1024 | 3.146 | 55.34 | 66.03 | 23.04 | 2.40x |
| 2048x2048 | 12.583 | 203.80 | 213.31 | 74.71 | 2.73x |

At 128x128 the one-shot and chunked paths are within noise.  By 256x256 the
chunked path is 1.46x faster, and the advantage grows to 2.2–2.7x for the
larger crops.  The one-shot libdeflate stream also produces 3.9% to 11.5%
smaller output on the 256–2048 crops, so the default cutoff is a speed choice;
it remains **128 KiB** of filtered data, matching the default chunk size.

## Compression backends

libdeflate handles the complete-stream paths: forced single-stream encoding,
APNG frames, `piBP` chunk decompression, and CRC-32/Adler-32.  zlib-ng
provides the streaming API used by the independent-chunk encoder and streaming
PNG decode.  Parallel `piBP` decoding uses the bundled `include/pidb.h` engine
(`src/pidb_impl.cpp`); see [`pidb-integration.md`](pidb-integration.md).

Measured on the 551-file sample (4.30 GB raw; all 551 files encoded) with
`-b 128 -p 0 -l 6`, best of two runs per file.  Times are the sum of per-file
wall time; CPU is child user+sys time; RSS is the per-process peak.
Single-stream numbers use `--cutoff 131072`; the `piBP` row runs pibp on
multi-chunk output so the parallel decoder is used.

| Mode | Wall | CPU | MB/s wall | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| default multi-chunk | 27.14 s | 88.99 s | 158.6 | 733.087 | 5.871 | 397.1 |
| forced single stream | 54.23 s | 58.26 s | 79.4 | 722.574 | 5.956 | 391.3 |
| `piBP` decode | 24.41 s | 91.85 s | 176.3 | 733.087 | 5.871 | 408.0 |

The forced single stream is 2.00x slower in wall time than the parallel
default but uses 34.5% less CPU and produces 1.43% smaller output overall.
Per file, single-stream output was smaller on 410 files, identical on 28, and
larger on 113:

| Raw size | Files | Default ms | Single ms | Single/default | Output vs default |
| --- | ---: | ---: | ---: | ---: | ---: |
| <1 MB | 97 | 3,289 | 3,609 | 0.91x | -0.473% |
| 1-5 MB | 137 | 4,829 | 7,212 | 0.67x | -1.263% |
| 5-20 MB | 273 | 12,333 | 26,538 | 0.46x | -1.920% |
| 20+ MB | 44 | 6,687 | 16,872 | 0.40x | -1.203% |
| **Total** | **551** | **27,138** | **54,231** | **0.50x** | **-1.434%** |

The `piBP` decode path was 10.1% faster end-to-end than encoding the original
PNG, with about 3% more CPU and identical output.

### APNG files

The 551-file sample contains 25 APNG files, so all 186 local APNG files were
also measured separately: 186 files, 17.82 GB of raw pixels including frames
and 10,837 non-default animation frames.  Five files were rejected: four
exceed the 512 MiB raw APNG budget and one has an invalid `tRNS` chunk.  The
181 successful files total 13.19 GB raw (0.73 GB default image, 12.47 GB frame
data) and 9,810 frames.

Measured with `-b 128 -p 0 -l 6`, best of two runs per file:

| Backend | Wall | CPU | MB/s wall | MB/s CPU | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| libdeflate | 80.54 s | 89.29 s | 163.8 | 147.8 | 1151.521 | 11.459 | 396.9 |

CPU utilization was about 1.1 cores because APNG frames are compressed
sequentially.  The 100+ MB files account for just over half of the wall time:

| Raw size | Files | Wall s | Output MB |
| --- | ---: | ---: | ---: |
| <1 MB | 6 | 0.03 | 0.585 |
| 1-10 MB | 31 | 1.29 | 24.620 |
| 10-100 MB | 105 | 36.88 | 640.218 |
| 100+ MB | 39 | 42.34 | 486.097 |
| **Total** | **181** | **80.54** | **1151.521** |

## Filter search

The automatic filter mode samples boundary rows from chunks spread across the
image plus a few contiguous blocks, compresses the sample with each candidate
strategy, and applies the smallest result to the whole image.  The candidates
are the six fast strategies: None, Sub, Up, Average, Paeth, and MinSum
(`5` in oxipng filter numbering).
The sample is capped at 256 KiB, and the sample compression level is capped at
6, 5, or 4 for images above 16 MiB or 64 MiB of filtered data.  A full six-way
trial would be too expensive on large images.

A 551-file sample was drawn deterministically from a snapshot of a local
PNG/APNG collection (4,580 candidates, 34.6 GB raw) using the 4 GiB raw target
in `make-png-corpus.py`.  The sample totals 4.30 GB of raw pixel data and
includes 25 APNG files and 21 files below 64 KiB raw.  All 551 files encoded
correctly.

Output sizes are deterministic; timings used the best of two runs for `auto`
and `sub` and one run for the other strategies.  The selected strategies were:

| Strategy | Files |
| --- | ---: |
| None | 176 |
| MinSum | 196 |
| Up | 42 |
| Paeth | 83 |
| Sub | 41 |
| Average | 13 |

Compared with always using Sub:

- median output-size improvement: **10.9%**
- mean improvement: 10.9%
- best case: 1.64x smaller
- worst case: 10.7% larger (13 of 551 files were worse than Sub)

The search matched the best of the six fixed/heuristic strategies on 347 of the
551 files.  The remaining differences were usually small; sample-based selection
is not a global optimum, particularly when an image mixes large flat areas with
detailed regions.  The auto path was 2.2 ms slower than `--filter sub` per file
at the median, 8.6 ms at the mean, and 765 ms in the worst case (an APNG).
Images below 64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 551-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 733.087 | — | — | — | 27.3 s | 1.00x |
| bigrams | 728.952 | -0.564% | 297 | 250 | 34.4 s | 1.26x |
| bigent | 742.490 | +1.283% | 329 | 222 | 43.1 s | 1.58x |
| entropy | 754.282 | +2.891% | 313 | 226 | 32.8 s | 1.20x |
| brute | 726.723 | -0.868% | 324 | 222 | 66.0 s | 2.42x |

The "files smaller/larger" counts are over the 551 images; files with identical
sizes are omitted from those two columns.  `brute` reduces total output the
most on this sample, by 0.87%, at 2.42x total encoding time.  `bigrams` gives
a smaller gain at lower cost, while `bigent` and `entropy` are larger than
`auto` overall (+1.28% and +2.89%).  `auto` remains the default because its
sample-based search is much cheaper than a full encode per candidate.

`--filter` accepts the same strategy numbers as oxipng (`0`–`9`) and accepts a
list such as `--filter 0,1,6-9`.  A list fully encodes every candidate and keeps
the smallest output, so unlike a single greedy `brute` run it is never larger
than any listed strategy; the cost is one full encode per candidate.

`all` expands to `0-13` and includes the four pibp extras.  Two shorter presets
are available: `fast` is `0,13` (`none`, `lz77entropy`) and `good` is
`0,8,9,13` (`none`, `bigent`, `brute`, `lz77entropy`).

On the same 551-file sample (4.30 GB raw), measured in one run with
`-b 128 -p 0 -l 6`:

| Preset | Filters | Total output MB | vs all 14 | Wall time |
| --- | --- | ---: | ---: | ---: |
| `fast` | `0,13` | 722.195 | +0.301% | 65.2 s |
| `good` | `0,8,9,13` | 720.473 | +0.062% | 158.1 s |
| `all` | `0-13` | 720.025 | — | 378.3 s |

`fast` uses only two full encodes; `good` reaches within 0.062% of all fourteen
strategies with four, saving 1.72 MB over `fast` while taking 92.9 s longer.
`brute` is part of `good`
because it is the strongest of the four opt-in strategies on this sample,
though it costs 2.42x `auto` by itself.

## Retained extra selectors

Numbers 10–13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 551-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.384% | +3.542% | 2.89 s | 81.0 s |
| 11 | `conditionalentropy` | +0.444% | +3.753% | 5.37 s | 150.3 s |
| 12 | `lz77` | +0.301% | +0.934% | 5.35 s | 147.8 s |
| 13 | `lz77entropy` | +0.024% | +0.696% | 6.65 s | 173.5 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
551-file sample `brute` is slightly closer (+0.691%) than `lz77entropy`
(+0.696%), which is second.  The other extras are cheaper but lose more size;
none replaces `auto` for the default.

## Allocator

Static musl builds were made with Clang and an `x86_64-linux-musl` cross
sysroot (GCC 11.2.1 libstdc++), with and without mimalloc.  Five runs were
measured; the table shows the best wall time and peak RSS from `wait4`.  The
decode row decodes a 303-chunk `piBP` file (17.37 MB) at 12 threads without
re-encoding.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 171.3 | 168.8 | 1.01x | 47.7 | 57.1 |
| medium auto | 61.3 | 59.7 | 1.03x | 24.1 | 35.1 |
| crop1024 auto | 23.7 | 21.0 | 1.13x | 13.8 | 21.1 |
| small auto (128x128) | 1.5 | 1.5 | 1.00x | 13.8 | 13.8 |
| large sub, `-p 1` | 644.7 | 616.9 | 1.05x | 37.2 | 43.1 |
| decode `piBP`, `-p 12` | 22.2 | 18.9 | 1.17x | 56.8 | 91.0 |

Mimalloc helps most on parallel decoding (1.17x), 1024x1024 encoding (1.13x),
single-thread Sub compression (1.05x), and medium-image encoding (1.03x); it is
roughly neutral on the large and smallest images.  It costs 0–34 MiB extra
peak RSS.  On glibc the same comparison gave 0.96–1.01x (large auto 178.4 to
181.1 ms, decode 21.1 to 21.6 ms), so the built-in allocator is fine there.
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
