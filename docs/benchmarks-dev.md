# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.4.1, zlib-ng 2.3.3, five measured runs with the best wall time,
level 6, `--filter auto`, and `-p 0` (12 logical CPUs) unless stated otherwise.
The test images are the 4130x3024 RGB photograph and its square crops described
in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 180.73 | 185.90 | 207.3 | 19.801 | 1.892 |
| -b 64 | 184.08 | 190.57 | 203.5 | 18.216 | 2.057 |
| -b 128 | 183.17 | 187.01 | 204.6 | 17.366 | 2.157 |
| -b 256 | 186.95 | 190.91 | 200.4 | 17.050 | 2.198 |
| -b 512 | 180.53 | 186.14 | 207.5 | 16.850 | 2.224 |
| -b 1024 | 190.71 | 197.16 | 196.5 | 16.752 | 2.237 |
| -b 2048 | 198.24 | 206.06 | 189.0 | 16.731 | 2.239 |
| -b 4096 | 209.37 | 211.88 | 179.0 | 16.706 | 2.243 |

Speed is nearly flat up to 1 MiB, while ratio still improves with larger
chunks.  128 KiB is 1.5% slower than 512 KiB but 3.0% below its ratio on
this detailed photograph; 512 KiB to 1 MiB are worth using when ratio matters.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 7.95 | 8.50 | 98.9 | 0.331 | 2.377 |
| -b 64 | 7.74 | 8.22 | 101.6 | 0.321 | 2.453 |
| -b 128 | 8.70 | 9.17 | 90.4 | 0.314 | 2.502 |
| -b 256 | 12.13 | 12.37 | 64.8 | 0.311 | 2.527 |
| -b 512 | 18.13 | 18.42 | 43.4 | 0.310 | 2.533 |
| -b 1024 | 18.50 | 18.79 | 42.5 | 0.304 | 2.587 |
| -b 2048 | 18.20 | 18.40 | 43.2 | 0.304 | 2.587 |
| -b 4096 | 18.37 | 18.65 | 42.8 | 0.304 | 2.587 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 43 MB/s.  128 KiB keeps all cores busy and is within 1.2% of the
512 KiB ratio; 64 KiB is slightly faster but costs about 2% in ratio.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 22.68 | 23.05 | 138.7 | 1.478 | 2.128 |
| -b 64 | 23.71 | 25.22 | 132.7 | 1.405 | 2.238 |
| -b 128 | 24.90 | 25.09 | 126.3 | 1.361 | 2.312 |
| -b 256 | 22.68 | 24.31 | 138.7 | 1.344 | 2.341 |
| -b 512 | 25.98 | 26.89 | 121.1 | 1.333 | 2.360 |
| -b 1024 | 35.20 | 36.03 | 89.4 | 1.326 | 2.372 |
| -b 2048 | 49.46 | 50.95 | 63.6 | 1.324 | 2.376 |
| -b 4096 | 65.10 | 67.73 | 48.3 | 1.322 | 2.379 |

128 KiB is 4% faster than 512 KiB and 29% faster than 1 MiB, at 2.0% and
2.5% lower ratio respectively.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 76.55 | 77.66 | 164.4 | 6.931 | 1.815 |
| -b 64 | 74.97 | 79.44 | 167.8 | 6.572 | 1.914 |
| -b 128 | 78.73 | 79.82 | 159.8 | 6.411 | 1.963 |
| -b 256 | 79.38 | 84.89 | 158.5 | 6.318 | 1.992 |
| -b 512 | 75.54 | 79.54 | 166.6 | 6.283 | 2.003 |
| -b 1024 | 79.61 | 82.19 | 158.1 | 6.261 | 2.010 |
| -b 2048 | 91.34 | 92.66 | 137.8 | 6.251 | 2.013 |
| -b 4096 | 118.99 | 119.99 | 105.7 | 6.246 | 2.015 |

The default is **128 KiB**.  It keeps medium images parallel and is within
1–2% of the 512 KiB ratio on them, at a cost of about 3% on the large detailed
photograph.  Use a larger `-b` when ratio matters more than throughput.

## Single-shot cutoff

Comparison of one compressed chunk (`--cutoff 131072`, single-threaded) with
the chunked path (`-b 64 --cutoff 0`) for square crops.  The chunked path uses
12 threads for the automatic case.

| Image | Raw MB | One-shot ms | Chunked 1T ms | Chunked auto ms | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| 128x128 | 0.049 | 2.20 | 2.26 | 2.16 | 1.02x |
| 256x256 | 0.197 | 7.22 | 10.07 | 4.71 | 1.53x |
| 512x512 | 0.786 | 18.38 | 22.79 | 7.97 | 2.31x |
| 1024x1024 | 3.146 | 66.01 | 66.77 | 22.95 | 2.88x |
| 2048x2048 | 12.583 | 241.43 | 214.66 | 77.43 | 3.12x |

At 128x128 the one-shot and chunked paths are within noise.  By 256x256 the
chunked path is 1.53x faster, and the advantage grows to 2.3–3.1x for the
larger crops.  The default cutoff is therefore **128 KiB** of filtered data,
matching the default chunk size.

## Filter search

The automatic filter mode samples boundary rows from chunks spread across the
image plus a few contiguous blocks, compresses the sample with each candidate
strategy, and applies the smallest result to the whole image.  The candidates
are the six fast strategies: None, Sub, Up, Average, Paeth, and MinSum
(`5` in oxipng filter numbering).
The sample is capped at 256 KiB, and the sample compression level is capped at
6, 5, or 4 for images above 16 MiB or 64 MiB of filtered data.  A full six-way
trial would be too expensive on large images.

A 500-file sample was drawn deterministically from a snapshot of a local PNG
collection (4,314 files, 33.5 GB raw), keeping files with at least 200 KiB of
raw pixels.  The sample totals 3.84 GB of raw pixel data.  The collection
changes over time, so the measurements describe this fixed snapshot rather than
a stable live corpus.  All 500 encoded correctly.

Output sizes are deterministic; timings used the best of two runs for `auto`
and `sub` and one run for the other strategies.  The selected strategies were:

| Strategy | Files |
| --- | ---: |
| None | 158 |
| MinSum | 173 |
| Up | 54 |
| Paeth | 76 |
| Sub | 28 |
| Average | 11 |

Compared with always using Sub:

- median output-size improvement: **10.6%**
- mean improvement: 10.8%
- best case: 1.68x smaller
- worst case: 8.6% larger (17 of 500 files were worse than Sub)

The search matched the best of the six fixed/heuristic strategies on 311 of the
500 files.  The remaining differences were usually small; sample-based selection
is not a global optimum, particularly when an image mixes large flat areas with
detailed regions.  The auto path was 2.8 ms slower than `--filter sub` per file
at the median, 5.1 ms at the mean, and 45.1 ms in the worst case.  Images below
64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 500-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 533.629 | — | — | — | 14.7 s | 1.00x |
| bigrams | 532.953 | -0.127% | 262 | 238 | 15.9 s | 1.08x |
| bigent | 533.258 | -0.070% | 308 | 190 | 18.4 s | 1.25x |
| entropy | 534.518 | +0.167% | 289 | 203 | 15.3 s | 1.04x |
| brute | 529.691 | -0.738% | 306 | 194 | 25.7 s | 1.74x |

The "files smaller/larger" counts are over the 500 images; files with identical
sizes are omitted from those two columns.  `brute` reduces total output the
most on this sample, by 0.74%, at 1.74x total encoding time.  `bigrams` and
`bigent` give smaller gains at lower cost, while `entropy` is slightly larger
overall.  `auto` remains the default because its sample-based search is much
cheaper than a full encode per candidate.

`--filter` accepts the same strategy numbers as oxipng (`0`–`9`) and accepts a
list such as `--filter 0,1,6-9`.  A list fully encodes every candidate and keeps
the smallest output, so unlike a single greedy `brute` run it is never larger
than any listed strategy; the cost is one full encode per candidate.

`all` expands to `0-13` and includes the four pibp extras.  Two shorter presets
are available: `fast` is `0,13` (`none`, `lz77entropy`) and `good` is
`0,8,9,13` (`none`, `bigent`, `brute`, `lz77entropy`).

On the same 500-file sample (3.84 GB raw), measured in one run with
`-b 128 -p 0 -l 6`:

| Preset | Filters | Total output MB | vs all 14 | Wall time |
| --- | --- | ---: | ---: | ---: |
| `fast` | `0,13` | 530.004 | +0.514% | 27.5 s |
| `good` | `0,8,9,13` | 527.475 | +0.035% | 59.3 s |
| `all` | `0-13` | 527.292 | — | 135.0 s |

`fast` uses only two full encodes; `good` reaches within 0.035% of all fourteen
strategies with four, adding `bigent` and `brute` for 2.53 MB and 31.8 s.
`brute` is part of `good` because it is the strongest of the four opt-in
strategies on this sample, though it costs 1.74x `auto` by itself.

## Retained extra selectors

Numbers 10–13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 500-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +1.802% | +1.589% | 1.64 s | 64.7 s |
| 11 | `conditionalentropy` | +2.146% | +2.723% | 2.97 s | 113.5 s |
| 12 | `lz77` | +0.857% | +0.888% | 3.03 s | 114.5 s |
| 13 | `lz77entropy` | +0.082% | +0.678% | 3.60 s | 134.8 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
500-file sample `brute` is closer (+0.361%), with `lz77entropy` second.  The
other extras are cheaper but lose more size; none replaces `auto` for the
default.

## Allocator

Static musl builds were made with Clang and an `x86_64-linux-musl` cross
sysroot (GCC 11.2.1 libstdc++), with and without mimalloc.  Five runs were
measured; the table shows the best wall time and peak RSS from `wait4`.  The
decode row uses a 303-chunk `piBP` file at 12 threads.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 174.1 | 170.4 | 1.02x | 48.2 | 57.1 |
| medium auto | 62.8 | 61.0 | 1.03x | 24.2 | 35.0 |
| crop1024 auto | 23.1 | 21.0 | 1.10x | 12.2 | 21.1 |
| small auto (128x128) | 1.7 | 1.8 | 0.94x | 5.5 | 5.6 |
| large sub, `-p 1` | 653.2 | 621.9 | 1.05x | 37.2 | 43.0 |
| decode `piBP`, `-p 12` | 44.1 | 38.8 | 1.14x | 55.8 | 85.0 |

Mimalloc helps most on parallel decoding (1.14x) and 1024x1024 images (1.10x),
is roughly neutral on large encoding, and is slightly slower on the small
image.  It costs 0.1–29 MiB extra peak RSS.  On glibc the same comparison gave
0.97–1.11x (large auto 183.8 to 178.2 ms, decode 45.3 to 40.9 ms), so the
built-in allocator is fine there.  `make musl` enables mimalloc by default;
`MUSL_MIMALLOC=0` disables it.

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```

The filter and allocator measurements used the same binary with
`-p 0 --filter auto` (or `sub`) and `-f`.
