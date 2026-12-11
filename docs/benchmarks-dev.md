# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, and filter search.  They are primarily useful
when changing the encoder.  User-facing throughput, thread scaling, and
comparison with other encoders are in [`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, zlib-ng 2.3.3, five measured runs with the best wall time, level 6,
`--filter auto`, and `-p 0` (12 logical CPUs) unless stated otherwise.

## Chunk size

### 5120x2880 RGB, 44.237 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 233.41 | 244.18 | 189.5 | 9.338 | 4.737 |
| -b 64 | 241.60 | 242.52 | 183.1 | 9.200 | 4.808 |
| -b 128 | 242.28 | 248.28 | 182.6 | 9.114 | 4.854 |
| -b 256 | 238.95 | 254.89 | 185.1 | 9.071 | 4.877 |
| -b 512 | 251.28 | 265.93 | 176.0 | 9.051 | 4.888 |
| -b 1024 | 245.65 | 257.46 | 180.1 | 9.041 | 4.893 |
| -b 2048 | 253.53 | 260.13 | 174.5 | 9.036 | 4.896 |
| -b 4096 | 254.31 | 255.11 | 174.0 | 9.033 | 4.897 |

At this size the speed is nearly flat, while the ratio still improves with
larger chunks.  128 KiB is within 0.7% of the 512 KiB ratio and within 4% of
the fastest time.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 6.44 | 6.94 | 122.1 | 0.123 | 6.369 |
| -b 64 | 6.62 | 6.73 | 118.8 | 0.121 | 6.496 |
| -b 128 | 7.55 | 8.28 | 104.2 | 0.120 | 6.577 |
| -b 256 | 10.63 | 10.80 | 74.0 | 0.119 | 6.604 |
| -b 512 | 16.01 | 16.61 | 49.1 | 0.119 | 6.622 |
| -b 1024 | 22.04 | 22.52 | 35.7 | 0.119 | 6.633 |
| -b 2048 | 21.22 | 21.82 | 37.1 | 0.119 | 6.633 |
| -b 4096 | 21.30 | 22.19 | 36.9 | 0.119 | 6.633 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 49 MB/s.  128 KiB keeps all cores busy and is within 1% of the 512 KiB
ratio; 64 KiB is slightly faster but costs about 1% in ratio.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 22.83 | 23.03 | 137.8 | 0.561 | 5.610 |
| -b 64 | 23.50 | 24.09 | 133.9 | 0.549 | 5.726 |
| -b 128 | 22.97 | 23.64 | 136.9 | 0.544 | 5.785 |
| -b 256 | 22.88 | 25.43 | 137.5 | 0.541 | 5.812 |
| -b 512 | 26.25 | 30.60 | 119.9 | 0.540 | 5.828 |
| -b 1024 | 41.29 | 41.70 | 76.2 | 0.539 | 5.837 |
| -b 2048 | 66.26 | 67.17 | 47.5 | 0.539 | 5.839 |
| -b 4096 | 92.15 | 93.66 | 34.1 | 0.538 | 5.843 |

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 71.18 | 71.51 | 176.8 | 2.365 | 5.319 |
| -b 64 | 70.09 | 75.21 | 179.5 | 2.324 | 5.415 |
| -b 128 | 74.64 | 75.17 | 168.6 | 2.298 | 5.475 |
| -b 256 | 75.38 | 86.05 | 166.9 | 2.288 | 5.500 |
| -b 512 | 73.27 | 75.28 | 171.7 | 2.281 | 5.515 |
| -b 1024 | 72.86 | 76.16 | 172.7 | 2.279 | 5.522 |
| -b 2048 | 89.27 | 90.95 | 140.9 | 2.277 | 5.525 |
| -b 4096 | 141.27 | 143.39 | 89.1 | 2.277 | 5.527 |

The default is **128 KiB**.  It keeps medium images parallel and costs about
0.7% in ratio on large images compared with 512 KiB.

## Single-shot cutoff

Comparison of one compressed chunk (`--cutoff 131072`, single-threaded) with
the chunked path (`-b 64 --cutoff 0`) for square crops.  The chunked path uses
12 threads for the automatic case.

| Image | Raw MB | One-shot ms | Chunked 1T ms | Chunked auto ms | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| 128x128 | 0.049 | 2.49 | 2.42 | 2.31 | 1.08× |
| 256x256 | 0.197 | 7.60 | 13.45 | 5.18 | 1.47× |
| 512x512 | 0.786 | 21.63 | 26.79 | 7.45 | 2.90× |
| 1024x1024 | 3.146 | 93.34 | 91.72 | 23.20 | 4.02× |
| 2048x2048 | 12.583 | 351.76 | 356.12 | 73.23 | 4.80× |

Below roughly 128 KiB the chunked and one-shot paths are indistinguishable.
Above it, splitting quickly wins.  The default cutoff is therefore **128 KiB**,
matching the default chunk size.

## Filter search

The automatic filter mode samples boundary rows from chunks spread across the
image plus a few contiguous blocks, compresses the sample with each candidate
strategy, and applies the smallest result to the whole image.  The full
six-way trial would be too expensive on large images.

A real-world check used 375 PNG files copied from the home directory into
tmpfs (193 MiB total).  374 encoded correctly and round-tripped through
Pillow, including four Adam7 interlaced files that were written back as
progressive images; one original file was truncated before the final
IDAT/IEND.

Filter search was evaluated on 105 images with at least 200 KiB of raw pixels.
Output sizes are deterministic; timings used the best of two runs for `auto`
and `sub` and one run for the other strategies.  The selected strategies were:

| Strategy | Files |
| --- | ---: |
| None | 49 |
| adaptive | 29 |
| Up | 12 |
| Paeth | 9 |
| Sub | 5 |
| Average | 1 |

Compared with always using Sub:

- median output-size improvement: **13.3%**
- mean improvement: 20.1%
- best case: 4.13× smaller
- worst case: 15.9% larger (7 of 105 files were worse than Sub)

The search matched the best of the six fixed/adaptive strategies on 72 of the
105 files.  The remaining differences were usually small; sample-based
selection is not a global optimum, particularly when an image mixes large flat
areas with detailed regions.  Search overhead measured against `--filter sub`
was 1.0 ms median, 3.5 ms mean, and 50.7 ms worst case.  Images below 64 KiB
of filtered data skip the search and use Sub.

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```
