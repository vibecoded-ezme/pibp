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
| OS | Arch Linux, kernel 7.3.8-zen1 |
| Compiler | GCC 16.2.1 |
| pibp | 0.4.1 |
| Compression | zlib-ng 2.3.3 |
| Storage | tmpfs |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Allocator | glibc malloc unless stated otherwise |
| Date | 2026-12-12 |

The test images are two real-world files: a 4130x3024 RGB photograph
(37.467 MB raw) and a 2374x1334 RGBA screenshot (12.668 MB raw), plus square
crops of the photograph.  Throughput is based on raw unfiltered pixel bytes.
Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 653.54 | 667.82 | 57.3 | 17.366 | 2.157 |
| -p 2 | 391.87 | 393.10 | 95.6 | 17.366 | 2.157 |
| -p 4 | 249.02 | 252.62 | 150.5 | 17.366 | 2.157 |
| -p 6 | 199.51 | 206.83 | 187.8 | 17.366 | 2.157 |
| -p 8 | 195.92 | 196.48 | 191.2 | 17.366 | 2.157 |
| -p 10 | 181.29 | 182.61 | 206.7 | 17.366 | 2.157 |
| -p 12 | 185.42 | 190.90 | 202.1 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 264.13 | 265.80 | 48.0 | 2.916 | 4.345 |
| -p 2 | 156.89 | 158.47 | 80.7 | 2.916 | 4.345 |
| -p 4 | 95.82 | 98.90 | 132.2 | 2.916 | 4.345 |
| -p 6 | 74.50 | 76.02 | 170.0 | 2.916 | 4.345 |
| -p 8 | 70.38 | 70.63 | 180.0 | 2.916 | 4.345 |
| -p 10 | 64.18 | 67.44 | 197.4 | 2.916 | 4.345 |
| -p 12 | 64.48 | 65.48 | 196.5 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 3.5x faster than one thread on the large image
and 4.1x on the medium image; most of the gain arrives by four to six threads.

## Compared with other encoders

The single-stream numbers below compress exactly the same Sub-filtered bytes in
one zlib stream; the pibp rows use `--filter sub` so the backends are compared
on identical input.  They are compression-only: PNG decoding and row filtering
are excluded.  The `pibp` lines are end-to-end and include decoding, filtering,
compression, and writing.

The single-stream backends were zlib 1.4, zlib-ng 2.3.3, and libdeflate 1.26.
Level 6 numbers are the best of five runs; level 9 numbers are the best of
three.

### 4130x3024 RGB, 37.467 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 1845.6 ms | 20.293 | 1.846 |
| zlib-ng | 6 | 555.9 ms | 20.363 | 1.840 |
| libdeflate | 6 | 458.9 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 624.4 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 191.1 ms | 20.665 | 1.813 |
| zlib | 9 | 4433.8 ms | 19.816 | 1.891 |
| zlib-ng | 9 | 1543.3 ms | 19.360 | 1.935 |
| libdeflate | 9 | 872.6 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 322.4 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 2.4x faster than libdeflate, 2.9x
faster than zlib-ng, and 9.7x faster than zlib, with output 3.9% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 2.7x faster
than libdeflate and 4.8x faster than zlib-ng, and its ratio is within 1.4% of
zlib-ng's single-stream result.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 754.8 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 277.3 ms | 3.269 | 3.876 |
| libdeflate | 6 | 151.4 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 294.6 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 71.0 ms | 3.338 | 3.795 |
| zlib | 9 | 6779.7 ms | 3.126 | 4.053 |
| zlib-ng | 9 | 1986.5 ms | 3.114 | 4.068 |
| libdeflate | 9 | 1196.7 ms | 3.135 | 4.040 |
| pibp, `-p 12` | 9 | 278.2 ms | 3.201 | 3.958 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 2.1x faster
than libdeflate, 3.9x faster than zlib-ng, and 10.6x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 7.4% smaller than level 6
for 1.8x the 12-thread time (2.6x at one thread).  On the screenshot the gain is
3.3% for 4.0x the 12-thread time (7.0x at one thread).  Level 6 remains the
default; level 9 is useful only when ratio matters more than encoding time.

## Auto filter search

A 500-file sample was drawn deterministically from a snapshot of a local PNG
collection (4,314 files, 33.5 GB raw), keeping files with at least 200 KiB of
raw pixels.  The sample totals 3.84 GB of raw pixel data.  The collection
changes over time, so the measurements describe this fixed snapshot rather than
a stable live corpus.  All 500 encoded correctly.

The default `--filter auto` improved output size over always using Sub:

- median improvement: **10.6%**
- mean improvement: 10.8%
- best case: 1.68x smaller
- 17 of 500 files were worse than Sub; worst case was 8.6% larger

The selected strategies were None on 158 files, MinSum on 173, Up on 54, Paeth
on 76, Sub on 28, and Average on 11.  The search matched the best of the six
fixed/heuristic strategies on 311 of the 500 files.  The auto path was 2.8 ms
slower than `--filter sub` per file at the median (5.1 ms mean, 45.1 ms worst).
Images below 64 KiB of filtered data skip the search and use Sub.  Detailed
strategy counts, selection accuracy, opt-in strategies, and allocator
measurements are in [`benchmarks-dev.md`](benchmarks-dev.md).

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```

The default choices those measurements support are discussed in
[`benchmarks-dev.md`](benchmarks-dev.md).
