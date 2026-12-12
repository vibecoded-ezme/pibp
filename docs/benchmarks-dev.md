# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.3.0, zlib-ng 2.3.3, five measured runs with the best wall time,
level 6, `--filter auto`, and `-p 0` (12 logical CPUs) unless stated otherwise.
The test images are the 4130x3024 RGB photograph and its square crops described
in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 282.31 | 283.28 | 132.7 | 19.801 | 1.892 |
| -b 64 | 280.14 | 282.39 | 133.7 | 18.216 | 2.057 |
| -b 128 | 282.17 | 283.67 | 132.8 | 17.366 | 2.157 |
| -b 256 | 279.53 | 280.67 | 134.0 | 17.050 | 2.198 |
| -b 512 | 284.99 | 291.24 | 131.5 | 16.850 | 2.224 |
| -b 1024 | 288.10 | 290.95 | 130.0 | 16.752 | 2.237 |
| -b 2048 | 307.27 | 310.71 | 121.9 | 16.731 | 2.239 |
| -b 4096 | 315.05 | 317.37 | 118.9 | 16.706 | 2.243 |

Speed is nearly flat up to 1 MiB, while ratio still improves with larger
chunks.  128 KiB is within 1% of the 512 KiB time but 3.0% below its ratio on
this detailed photograph; 512 KiB to 1 MiB are worth using when ratio matters.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 8.79 | 9.01 | 89.5 | 0.331 | 2.377 |
| -b 64 | 9.02 | 9.52 | 87.2 | 0.321 | 2.453 |
| -b 128 | 10.17 | 10.45 | 77.3 | 0.314 | 2.502 |
| -b 256 | 13.46 | 13.60 | 58.4 | 0.311 | 2.527 |
| -b 512 | 19.61 | 19.93 | 40.1 | 0.310 | 2.533 |
| -b 1024 | 19.88 | 20.36 | 39.6 | 0.304 | 2.587 |
| -b 2048 | 20.46 | 20.75 | 38.4 | 0.304 | 2.587 |
| -b 4096 | 19.80 | 20.33 | 39.7 | 0.304 | 2.587 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 40 MB/s.  128 KiB keeps all cores busy and is within 1.2% of the
512 KiB ratio; 64 KiB is slightly faster but costs about 2% in ratio.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 29.21 | 29.36 | 107.7 | 1.478 | 2.128 |
| -b 64 | 29.49 | 30.16 | 106.7 | 1.405 | 2.238 |
| -b 128 | 29.40 | 29.95 | 107.0 | 1.361 | 2.312 |
| -b 256 | 29.61 | 29.80 | 106.2 | 1.344 | 2.341 |
| -b 512 | 32.87 | 33.23 | 95.7 | 1.333 | 2.360 |
| -b 1024 | 42.38 | 42.85 | 74.2 | 1.326 | 2.372 |
| -b 2048 | 58.17 | 58.23 | 54.1 | 1.324 | 2.376 |
| -b 4096 | 71.85 | 72.94 | 43.8 | 1.322 | 2.379 |

128 KiB is 12% faster than 512 KiB and 44% faster than 1 MiB, at 2.0% and
2.5% lower ratio respectively.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 102.24 | 102.94 | 123.1 | 6.931 | 1.815 |
| -b 64 | 102.57 | 103.25 | 122.7 | 6.572 | 1.914 |
| -b 128 | 103.00 | 105.40 | 122.2 | 6.411 | 1.963 |
| -b 256 | 105.81 | 106.80 | 118.9 | 6.318 | 1.992 |
| -b 512 | 103.59 | 104.81 | 121.5 | 6.283 | 2.003 |
| -b 1024 | 108.33 | 109.62 | 116.2 | 6.261 | 2.010 |
| -b 2048 | 118.04 | 119.86 | 106.6 | 6.251 | 2.013 |
| -b 4096 | 148.89 | 149.22 | 84.5 | 6.246 | 2.015 |

The default is **128 KiB**.  It keeps medium images parallel and is within
1–2% of the 512 KiB ratio on them, at a cost of about 3% on the large detailed
photograph.  Use a larger `-b` when ratio matters more than throughput.

## Single-shot cutoff

Comparison of one compressed chunk (`--cutoff 131072`, single-threaded) with
the chunked path (`-b 64 --cutoff 0`) for square crops.  The chunked path uses
12 threads for the automatic case.

| Image | Raw MB | One-shot ms | Chunked 1T ms | Chunked auto ms | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| 128x128 | 0.049 | 2.11 | 2.15 | 2.21 | 0.95x |
| 256x256 | 0.197 | 7.73 | 10.94 | 4.96 | 1.56x |
| 512x512 | 0.786 | 19.86 | 26.45 | 9.09 | 2.19x |
| 1024x1024 | 3.146 | 71.62 | 79.81 | 29.48 | 2.43x |
| 2048x2048 | 12.583 | 266.79 | 267.30 | 102.20 | 2.61x |

At 128x128 the one-shot and chunked paths are within noise.  By 256x256 the
chunked path is 1.56x faster, and the advantage grows to 2.2–2.6x for the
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

A real-world check used 80 PNG files copied from the home directory into tmpfs
(1.41 GB of raw pixel data).  All 80 encoded correctly and round-tripped
through Pillow.

Filter search was evaluated on the 74 images with at least 200 KiB of raw
pixels.  Output sizes are deterministic; timings used the best of two runs for
`auto` and `sub` and one run for the other strategies.  The selected strategies
were:

| Strategy | Files |
| --- | ---: |
| None | 12 |
| MinSum | 32 |
| Up | 8 |
| Paeth | 20 |
| Sub | 1 |
| Average | 1 |

Compared with always using Sub:

- median output-size improvement: **8.4%**
- mean improvement: 10.5%
- best case: 1.45x smaller
- worst case: 0.2% larger (1 of 74 files was worse than Sub)

The search matched the best of the six fixed/heuristic strategies on 49 of the
74 files.  The remaining differences were usually small; sample-based selection
is not a global optimum, particularly when an image mixes large flat areas with
detailed regions.  The auto path was 7.0 ms slower than `--filter sub` per file
at the median, 11.7 ms at the mean, and 35.8 ms in the worst case.  Images below
64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over all 80 corpus files produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 486.594 | — | — | — | 10.1 s | 1.00x |
| bigrams | 486.044 | -0.113% | 54 | 19 | 11.1 s | 1.10x |
| bigent | 485.979 | -0.126% | 55 | 18 | 12.2 s | 1.21x |
| entropy | 488.327 | +0.356% | 40 | 33 | 10.4 s | 1.03x |
| brute | 487.219 | +0.128% | 45 | 29 | 17.7 s | 1.76x |

The "files smaller/larger" counts are over the 74 qualified images; files with
identical sizes are omitted from those two columns.  Only
`bigrams` and `bigent` reduce total output, by about 0.11–0.13%, at 10–21% more
total encoding time; `entropy` and `brute` are slightly larger overall.  `auto`
therefore stays on the six fast strategies.

`--filter` accepts the same strategy numbers as oxipng (`0`–`9`) and accepts a
list such as `--filter 0,1,6-9`.  A list fully encodes every candidate and keeps
the smallest output, so unlike a single greedy `brute` run it is never larger
than any listed strategy; the cost is one full encode per candidate.

`all` expands to `0-13` and includes the four pibp extras.  Two shorter presets
are available: `fast` is `0,13` (`none`, `lz77entropy`) and `good` is
`0,8,9,13` (`none`, `bigent`, `brute`, `lz77entropy`).

On the 5,496-file corpus (3.81 GB of raw pixels), measured in one run with
`-b 128 -p 0 -l 6`:

| Preset | Filters | Total output MB | vs all 14 | Wall time |
| --- | --- | ---: | ---: | ---: |
| `fast` | `0,13` | 4449.422 | +0.303% | 332 s |
| `good` | `0,8,9,13` | 4437.598 | +0.036% | 761 s |
| `all` | `0-13` | 4435.983 | — | 2511 s |

`fast` uses only two full encodes; `good` reaches within 0.036% of all fourteen
strategies with four.  Brute is part of `good` because it is the most
CPU-efficient addition: adding it to `fast` (as `9,13`) lowers the total by
4.48 MB for 114 s.

## Retained extra selectors

Numbers 10–13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 298-file real-world sample described in
[experimental filters](experimental-filters.md).  "vs oracle" is the per-image
minimum of `lz77`, `lz77entropy`, `bigrams`, `brute`, `runlength`, and
`conditionalentropy`; CPU is total child user+sys time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.498% | +2.014% | 3.75 s | 35.9 s |
| 11 | `conditionalentropy` | +0.465% | +3.397% | 7.62 s | 70.3 s |
| 12 | `lz77` | +0.275% | +1.305% | 6.69 s | 66.0 s |
| 13 | `lz77entropy` | +0.027% | +0.336% | 8.80 s | 76.9 s |

`lz77entropy` is the closest to the oracle and beats `brute` on both datasets.
The other extras are cheaper but lose more size; none replaces `auto` for the
default.

## Allocator

Static musl builds were made with Zig 0.15.2, with and without mimalloc.
Five runs were measured; the table shows the best wall time and peak RSS from
`wait4`.  The decode row uses a 303-chunk `piBP` file at 12 threads.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 294.4 | 263.3 | 1.12x | 91.0 | 127.0 |
| medium auto | 87.2 | 78.9 | 1.11x | 27.7 | 51.0 |
| crop1024 auto | 30.0 | 25.6 | 1.17x | 11.8 | 19.0 |
| 063 auto | 10.4 | 6.9 | 1.50x | 13.2 | 23.0 |
| large sub, `-p 1` | 846.6 | 780.6 | 1.08x | 91.0 | 129.0 |
| decode `piBP`, `-p 12` | 29.5 | 26.4 | 1.12x | 90.4 | 121.0 |

Mimalloc helps most on small images and parallel decoding, at a cost of roughly
7–38 MiB extra peak RSS.  On glibc the same comparison gave only 1.01–1.09x
(large auto 283.0 to 274.5 ms, crop1024 29.5 to 27.0 ms), so the built-in
allocator is fine there.  `make musl` enables mimalloc by default;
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
