# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.5.0, zlib-ng 2.3.3, libdeflate 1.26, five measured runs with the best wall time,
level 6, `--filter auto`, and `-p 0` (12 logical CPUs) unless stated otherwise.
The test images are the 4130x3024 RGB photograph and its square crops described
in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 181.21 | 187.08 | 206.8 | 19.801 | 1.892 |
| -b 64 | 188.20 | 190.99 | 199.1 | 18.216 | 2.057 |
| -b 128 | 186.86 | 191.88 | 200.5 | 17.366 | 2.157 |
| -b 256 | 180.16 | 187.18 | 208.0 | 17.050 | 2.198 |
| -b 512 | 183.10 | 186.09 | 204.6 | 16.850 | 2.224 |
| -b 1024 | 185.01 | 194.95 | 202.5 | 16.752 | 2.237 |
| -b 2048 | 198.85 | 203.33 | 188.4 | 16.731 | 2.239 |
| -b 4096 | 209.51 | 210.94 | 178.8 | 16.706 | 2.243 |

Speed is nearly flat up to 1 MiB, while ratio still improves with larger
chunks.  128 KiB is 2% slower than 512 KiB and its ratio is 3.0% lower on
this detailed photograph; 512 KiB to 1 MiB are worth using when ratio matters.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 8.03 | 8.47 | 97.9 | 0.331 | 2.377 |
| -b 64 | 8.57 | 8.98 | 91.8 | 0.321 | 2.453 |
| -b 128 | 8.59 | 9.11 | 91.5 | 0.314 | 2.502 |
| -b 256 | 11.75 | 12.19 | 66.9 | 0.311 | 2.527 |
| -b 512 | 18.03 | 18.12 | 43.6 | 0.310 | 2.533 |
| -b 1024 | 15.75 | 16.13 | 49.9 | 0.295 | 2.669 |
| -b 2048 | 15.87 | 16.14 | 49.6 | 0.295 | 2.669 |
| -b 4096 | 15.68 | 15.99 | 50.2 | 0.295 | 2.669 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 43.6 MB/s.  128 KiB keeps all cores busy and is within 1.2% of the
512 KiB ratio; 32 KiB is slightly faster at 8.0 ms but produces 5.4% more
output.  At 1 MiB and larger the image fits in one libdeflate stream, which is
faster and smaller than the multi-chunk path.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 21.90 | 22.28 | 143.6 | 1.478 | 2.128 |
| -b 64 | 23.58 | 24.46 | 133.4 | 1.405 | 2.238 |
| -b 128 | 24.25 | 25.00 | 129.7 | 1.361 | 2.312 |
| -b 256 | 22.84 | 23.67 | 137.7 | 1.344 | 2.341 |
| -b 512 | 25.59 | 27.04 | 122.9 | 1.333 | 2.360 |
| -b 1024 | 35.38 | 35.87 | 88.9 | 1.326 | 2.372 |
| -b 2048 | 50.32 | 50.71 | 62.5 | 1.324 | 2.376 |
| -b 4096 | 56.23 | 56.68 | 55.9 | 1.244 | 2.529 |

128 KiB is 5% faster than 512 KiB and 46% faster than 1 MiB, at 2.0% and
2.5% lower ratio respectively.  At 4 MiB the whole image fits in one
libdeflate stream, which is smaller than any multi-chunk size.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 75.07 | 76.56 | 167.6 | 6.931 | 1.815 |
| -b 64 | 75.77 | 80.68 | 166.1 | 6.572 | 1.914 |
| -b 128 | 76.82 | 80.36 | 163.8 | 6.411 | 1.963 |
| -b 256 | 80.24 | 81.87 | 156.8 | 6.318 | 1.992 |
| -b 512 | 75.30 | 76.02 | 167.1 | 6.283 | 2.003 |
| -b 1024 | 80.68 | 82.02 | 156.0 | 6.261 | 2.010 |
| -b 2048 | 88.79 | 90.83 | 141.7 | 6.251 | 2.013 |
| -b 4096 | 120.42 | 121.67 | 104.5 | 6.246 | 2.015 |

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
| 128x128 | 0.049 | 2.16 | 2.12 | 2.20 | 0.98x |
| 256x256 | 0.197 | 6.26 | 10.13 | 4.54 | 1.38x |
| 512x512 | 0.786 | 15.70 | 22.89 | 8.30 | 1.89x |
| 1024x1024 | 3.146 | 56.89 | 66.52 | 22.89 | 2.49x |
| 2048x2048 | 12.583 | 205.22 | 216.13 | 76.02 | 2.70x |

At 128x128 the one-shot and chunked paths are within noise.  By 256x256 the
chunked path is 1.38x faster, and the advantage grows to 1.9–2.7x for the
larger crops.  The one-shot libdeflate stream also produces 3.9% to 11.5%
smaller output on the 256–2048 crops, so the default cutoff is a speed choice;
it remains **128 KiB** of filtered data, matching the default chunk size.

## Compression backends

libdeflate handles the complete-stream paths: forced single-stream encoding,
APNG frames, `piBP` chunk decompression, and CRC-32/Adler-32.  zlib-ng
provides the streaming API used by the independent-chunk encoder and streaming
PNG decode.

Measured on the 602-file sample (4.30 GB raw; 599 files encoded, 4.29 GB raw)
with `-b 128 -p 0 -l 6`, best of two runs per file.  Times are the sum of
per-file wall time; CPU is child user+sys time; RSS is the per-process peak.
Single-stream numbers use `--cutoff 131072`; the `piBP` row runs pibp on
multi-chunk output so the parallel decoder is used.

| Mode | Wall | CPU | MB/s wall | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| default multi-chunk | 25.42 s | 89.42 s | 168.7 | 749.407 | 5.721 | 163.2 |
| forced single stream | 54.19 s | 58.67 s | 79.1 | 736.038 | 5.825 | 164.6 |
| `piBP` decode | 21.94 s | 90.95 s | 195.4 | 749.407 | 5.721 | 165.5 |

The forced single stream is 2.13x slower in wall time than the parallel
default but uses 34% less CPU and produces 1.78% smaller output overall.  Per
file, single-stream output was smaller on 451 files, identical on 28, and
larger on 120:

| Raw size | Files | Default ms | Single ms | Single/default | Output vs default |
| --- | ---: | ---: | ---: | ---: | ---: |
| <1 MB | 83 | 2,123 | 2,237 | 0.95x | -0.133% |
| 1-5 MB | 182 | 6,090 | 9,086 | 0.67x | -0.532% |
| 5-20 MB | 294 | 12,132 | 27,666 | 0.44x | -2.361% |
| 20+ MB | 40 | 5,071 | 15,203 | 0.33x | -1.882% |
| **Total** | **599** | **25,416** | **54,192** | **0.47x** | **-1.784%** |

The `piBP` decode path was 13.7% faster end-to-end than encoding the original
PNG, with about 2% more CPU and identical output.

### APNG files

The 602-file sample contains 26 APNG files, so all 186 local APNG files were
also measured separately: 186 files, 17.82 GB of raw pixels including frames
and 10,837 non-default animation frames.  Five files were rejected: four
exceed the 512 MiB raw APNG budget and one has an invalid `tRNS` chunk.  The
181 successful files total 13.19 GB raw (0.73 GB default image, 12.47 GB frame
data) and 9,810 frames.

Measured with `-b 128 -p 0 -l 6`, best of two runs per file:

| Backend | Wall | CPU | MB/s wall | MB/s CPU | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| libdeflate | 80.18 s | 88.96 s | 164.6 | 148.3 | 1151.520 | 11.459 | 397.0 |

CPU utilization was about 1.1 cores because APNG frames are compressed
sequentially.  The 100+ MB files account for just over half of the wall time:

| Raw size | Files | Wall s | Output MB |
| --- | ---: | ---: | ---: |
| <1 MB | 6 | 0.03 | 0.585 |
| 1-10 MB | 31 | 1.28 | 24.620 |
| 10-100 MB | 105 | 36.68 | 640.218 |
| 100+ MB | 39 | 42.19 | 486.097 |
| **Total** | **181** | **80.18** | **1151.520** |

## Filter search

The automatic filter mode samples boundary rows from chunks spread across the
image plus a few contiguous blocks, compresses the sample with each candidate
strategy, and applies the smallest result to the whole image.  The candidates
are the six fast strategies: None, Sub, Up, Average, Paeth, and MinSum
(`5` in oxipng filter numbering).
The sample is capped at 256 KiB, and the sample compression level is capped at
6, 5, or 4 for images above 16 MiB or 64 MiB of filtered data.  A full six-way
trial would be too expensive on large images.

A 602-file sample was drawn deterministically from a snapshot of a local
PNG/APNG collection (4,543 candidates, 34.4 GB raw) using the 4 GiB raw target
in our methodology.  The sample totals 4.30 GB of raw pixel data and
includes 26 APNG files and 22 files below 64 KiB raw.  Three sample files are
rejected by pibp's APNG limits or validation, leaving 599 files (4.29 GB raw)
encoded correctly.

Output sizes are deterministic; timings used the best of two runs for `auto`
and `sub` and one run for the other strategies.  The selected strategies were:

| Strategy | Files |
| --- | ---: |
| None | 184 |
| MinSum | 192 |
| Up | 62 |
| Paeth | 88 |
| Sub | 60 |
| Average | 13 |

Compared with always using Sub:

- median output-size improvement: **10.2%**
- mean improvement: 10.5%
- best case: 4.24x smaller
- worst case: 13.2% larger (18 of 599 files were worse than Sub)

The search matched the best of the six fixed/heuristic strategies on 372 of the
599 files.  The remaining differences were usually small; sample-based selection
is not a global optimum, particularly when an image mixes large flat areas with
detailed regions.  The auto path was 2.1 ms slower than `--filter sub` per file
at the median, 8.1 ms at the mean, and 702 ms in the worst case (an APNG).
Images below 64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 599-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 749.407 | — | — | — | 25.8 s | 1.00x |
| bigrams | 748.107 | -0.174% | 318 | 279 | 30.1 s | 1.17x |
| bigent | 756.790 | +0.985% | 343 | 251 | 37.0 s | 1.43x |
| entropy | 767.051 | +2.354% | 329 | 258 | 29.0 s | 1.12x |
| brute | 743.067 | -0.846% | 371 | 226 | 58.2 s | 2.25x |

The "files smaller/larger" counts are over the 599 images; files with identical
sizes are omitted from those two columns.  `brute` reduces total output the
most on this sample, by 0.85%, at 2.25x total encoding time.  `bigrams` gives
a smaller gain at lower cost, `bigent` is slightly larger overall than auto,
and `entropy` is 2.35% larger.  `auto` remains the default because its
sample-based search is much cheaper than a full encode per candidate.

`--filter` accepts the same strategy numbers as oxipng (`0`–`9`) and accepts a
list such as `--filter 0,1,6-9`.  A list fully encodes every candidate and keeps
the smallest output, so unlike a single greedy `brute` run it is never larger
than any listed strategy; the cost is one full encode per candidate.

`all` expands to `0-13` and includes the four pibp extras.  Two shorter presets
are available: `fast` is `0,13` (`none`, `lz77entropy`) and `good` is
`0,8,9,13` (`none`, `bigent`, `brute`, `lz77entropy`).

On the same 599-file sample (4.29 GB raw), measured in one run with
`-b 128 -p 0 -l 6`:

| Preset | Filters | Total output MB | vs all 14 | Wall time |
| --- | --- | ---: | ---: | ---: |
| `fast` | `0,13` | 741.352 | +0.294% | 56.1 s |
| `good` | `0,8,9,13` | 739.480 | +0.041% | 134.6 s |
| `all` | `0-13` | 739.180 | — | 317.0 s |

`fast` uses only two full encodes; `good` reaches within 0.041% of all fourteen
strategies with four, adding 1.87 MB and 78.5 s.  `brute` is part of `good`
because it is the strongest of the four opt-in strategies on this sample,
though it costs 2.25x `auto` by itself.

## Retained extra selectors

Numbers 10–13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 599-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.384% | +2.752% | 2.89 s | 81.4 s |
| 11 | `conditionalentropy` | +0.444% | +2.942% | 5.37 s | 146.0 s |
| 12 | `lz77` | +0.301% | +0.922% | 5.34 s | 145.8 s |
| 13 | `lz77entropy` | +0.024% | +0.511% | 6.60 s | 171.7 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
599-file sample `brute` is closer (+0.333%), with `lz77entropy` second
(+0.511%).  The other extras are cheaper but lose more size; none replaces
`auto` for the default.

## Allocator

Static musl builds were made with Clang and an `x86_64-linux-musl` cross
sysroot (GCC 11.2.1 libstdc++), with and without mimalloc.  Five runs were
measured; the table shows the best wall time and peak RSS from `wait4`.  The
decode row decodes a 303-chunk `piBP` file (17.37 MB) at 12 threads without
re-encoding.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 178.3 | 169.0 | 1.06x | 48.1 | 57.1 |
| medium auto | 63.3 | 59.8 | 1.06x | 24.4 | 35.1 |
| crop1024 auto | 22.1 | 21.9 | 1.01x | 12.9 | 21.1 |
| small auto (128x128) | 1.5 | 1.4 | 1.07x | 12.9 | 12.9 |
| large sub, `-p 1` | 640.2 | 621.2 | 1.03x | 37.2 | 43.3 |
| decode `piBP`, `-p 12` | 22.9 | 21.3 | 1.08x | 56.4 | 91.0 |

Mimalloc helps most on parallel decoding (1.08x) and large/medium encoding
(1.06x), is slightly faster on single-thread Sub compression (1.03x) and the
small image (1.07x), and is roughly neutral on 1024x1024 (1.01x).  It costs
0–35 MiB extra peak RSS.  On glibc the same comparison gave 0.90–1.05x (large
auto 186.8 to 178.4 ms, decode 23.0 to 23.1 ms), so the built-in allocator is
fine there.  `make musl` enables mimalloc by default; `MUSL_MIMALLOC=0`
disables it.

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```

The filter and allocator measurements used the same binary with
`-p 0 --filter auto` (or `sub`) and `-f`.
