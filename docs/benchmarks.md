# Benchmarks

Single-machine measurements for the parallel encoder.  All times include PNG
decoding, unfiltering, row filtering, compression, and writing the output file;
they are not compression-only numbers.

This page covers results that matter when using `pibp`: throughput, ratio,
thread scaling, compression level, and comparison with other encoders.  The
measurements used to choose the chunk-size, cutoff, and filter-search defaults
are in [`benchmarks-dev.md`](benchmarks-dev.md).

## Setup

| Item | Value |
| --- | --- |
| CPU | AMD Ryzen 5 5600, 6 cores / 12 threads, 32 MiB L3 |
| Memory | 31 GiB |
| OS | Arch Linux, kernel 7.3.7-zen1 |
| Compiler | GCC 16.2.1 |
| Compression | zlib-ng 2.3.3 |
| Storage | tmpfs (`/tmp`) |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Date | 2026-12-10 |

The test images are the Plasma `Next` wallpaper, the ImageMagick `wizard`
image, and square crops of the wallpaper.  Throughput is based on raw
unfiltered pixel bytes.  Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 5120x2880 RGB, 44.237 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 1290.20 | 1295.39 | 34.3 | 9.114 | 4.854 |
| -p 2 | 688.30 | 694.41 | 64.3 | 9.114 | 4.854 |
| -p 4 | 390.12 | 390.38 | 113.4 | 9.114 | 4.854 |
| -p 6 | 290.55 | 298.35 | 152.3 | 9.114 | 4.854 |
| -p 8 | 276.89 | 278.72 | 159.8 | 9.114 | 4.854 |
| -p 10 | 244.04 | 248.40 | 181.3 | 9.114 | 4.854 |
| -p 12 | 235.15 | 237.59 | 188.1 | 9.114 | 4.854 |

Scaling is close to linear up to four threads and flattens as the six
physical cores and their SMT siblings are used.

### ImageMagick `wizard.png`, 6.483 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 65.14 | 65.69 | 99.5 | 1.309 | 4.954 |
| -p 2 | 63.95 | 64.40 | 101.4 | 1.309 | 4.952 |
| -p 4 | 42.34 | 43.28 | 153.1 | 1.309 | 4.952 |
| -p 6 | 35.42 | 36.14 | 183.0 | 1.309 | 4.952 |
| -p 8 | 38.11 | 39.28 | 170.1 | 1.309 | 4.952 |
| -p 10 | 35.64 | 35.74 | 181.9 | 1.309 | 4.952 |
| -p 12 | 34.51 | 34.80 | 187.8 | 1.309 | 4.952 |

The fixed filter-search cost is more noticeable at one and two threads on this
medium image, so those two configurations are nearly identical.

## Compared with other encoders

The single-stream numbers below compress exactly the same Sub-filtered bytes in
one zlib stream; the pibp rows use `--filter sub` so the backends are compared
on identical input.  They are compression-only: PNG decoding and row filtering
are excluded.  For context, on the 5120x2880 image decoding takes about
121 ms and filtering about 24 ms; on the 1024x1024 crop they take about 10 ms
and 2.3 ms.  The `pibp` lines are end-to-end and include decoding, filtering,
compression, and writing.

The single-stream backends were zlib 1.4, zlib-ng 2.3.3, and libdeflate 1.26.
Level 6 numbers are the best of five runs; level 9 numbers are the best of
three.

### 5120x2880 RGB, 44.237 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 3.58 s | 9.221 | 4.798 |
| zlib-ng | 6 | 1.14 s | 9.030 | 4.899 |
| libdeflate | 6 | 586.0 ms | 9.322 | 4.746 |
| pibp, `-p 1` | 6 | 1.27 s | 9.114 | 4.854 |
| pibp, `-p 12` | 6 | 227.4 ms | 9.114 | 4.854 |
| zlib | 9 | 50.57 s | 8.414 | 5.258 |
| zlib-ng | 9 | 13.62 s | 8.356 | 5.295 |
| libdeflate | 9 | 6.57 s | 8.554 | 5.172 |
| pibp, `-p 12` | 9 | 1.47 s | 8.570 | 5.162 |

At level 6 the parallel encoder is about 2.6× faster than libdeflate, 5.0×
faster than zlib-ng, and 16× faster than zlib, with a 0.9% larger output than
the best single-stream ratio.  At level 9 it is about 4.5× faster than
libdeflate and within 0.2% of its ratio.

### 1024x1024 RGB, 3.146 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 231.7 ms | 0.560 | 5.615 |
| zlib-ng | 6 | 74.3 ms | 0.538 | 5.845 |
| libdeflate | 6 | 36.4 ms | 0.570 | 5.519 |
| pibp, `-p 1` | 6 | 85.4 ms | 0.544 | 5.785 |
| pibp, `-p 12` | 6 | 17.8 ms | 0.544 | 5.785 |

### ImageMagick `wizard.png`, 6.483 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 88.4 ms | 1.351 | 4.800 |
| zlib-ng | 6 | 34.3 ms | 1.340 | 4.839 |
| libdeflate | 6 | 31.0 ms | 1.348 | 4.810 |
| pibp, `-p 1` | 6 | 59.6 ms | 1.358 | 4.774 |
| pibp, `-p 12` | 6 | 25.1 ms | 1.358 | 4.774 |

On this RGBA image the sequential PNG decode is a larger fraction of the
end-to-end time, so the parallel speedup over zlib-ng is smaller.  Parallel
decoding is the next step.

## Compression level

Level 9 is dramatically slower on these images: the 5120x2880 image takes about
12.4 s at one thread and 1.47 s at twelve threads, versus 1.27 s and 0.23 s at
level 6.  Level 6 remains the default.  Level 9 is useful only when ratio
matters more than encoding time.

## Auto filter search

A real-world check used 375 PNG files copied from the home directory into
tmpfs (193 MiB total).  374 encoded correctly and round-tripped through
Pillow, including four Adam7 interlaced files that were written back as
progressive images; one original file was truncated before the final
IDAT/IEND.

On the 105 images with at least 200 KiB of raw pixels, the default
`--filter auto` improved output size over always using Sub:

- median improvement: **13.3%**
- mean improvement: 20.1%
- best case: 4.13× smaller
- 7 of 105 files were worse than Sub; worst case was 15.9% larger

Search overhead measured against `--filter sub` was 1.0 ms median on those
files.  Images below 64 KiB of filtered data skip the search and use Sub.
Detailed strategy counts, selection accuracy, and the search threshold are in
[`benchmarks-dev.md`](benchmarks-dev.md).

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```

The default choices those measurements support are discussed in
[`benchmarks-dev.md`](benchmarks-dev.md).
