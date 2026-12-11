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
| pibp | 0.2.0 |
| Compression | zlib-ng 2.3.3 |
| Storage | tmpfs (`/tmp`) |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Allocator | glibc malloc unless stated otherwise |
| Date | 2026-12-11 |

The test images are two real-world files: a 4130x3024 RGB photograph
(37.467 MB raw) and a 2374x1334 RGBA screenshot (12.668 MB raw), plus square
crops of the photograph.  Throughput is based on raw unfiltered pixel bytes.
Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 815.51 | 816.67 | 45.9 | 17.366 | 2.157 |
| -p 2 | 514.02 | 520.91 | 72.9 | 17.366 | 2.157 |
| -p 4 | 361.78 | 362.79 | 103.6 | 17.366 | 2.157 |
| -p 6 | 306.83 | 309.17 | 122.1 | 17.366 | 2.157 |
| -p 8 | 302.52 | 305.01 | 123.9 | 17.366 | 2.157 |
| -p 10 | 290.29 | 290.52 | 129.1 | 17.366 | 2.157 |
| -p 12 | 282.49 | 284.83 | 132.6 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 314.47 | 317.65 | 40.3 | 2.916 | 4.345 |
| -p 2 | 191.35 | 193.49 | 66.2 | 2.916 | 4.345 |
| -p 4 | 127.20 | 127.71 | 99.6 | 2.916 | 4.345 |
| -p 6 | 101.79 | 102.57 | 124.5 | 2.916 | 4.345 |
| -p 8 | 98.38 | 99.26 | 128.8 | 2.916 | 4.345 |
| -p 10 | 93.41 | 93.93 | 135.6 | 2.916 | 4.345 |
| -p 12 | 88.87 | 90.94 | 142.5 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 2.9x faster than one thread on the large image
and 3.5x on the medium image; most of the gain arrives by four to six threads.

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
| zlib | 6 | 1.84 s | 20.293 | 1.846 |
| zlib-ng | 6 | 552.5 ms | 20.363 | 1.840 |
| libdeflate | 6 | 463.6 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 781.9 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 277.6 ms | 20.665 | 1.813 |
| zlib | 9 | 4.39 s | 19.816 | 1.891 |
| zlib-ng | 9 | 1.57 s | 19.360 | 1.935 |
| libdeflate | 9 | 886.5 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 377.7 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 1.7x faster than libdeflate, 2.0x
faster than zlib-ng, and 6.6x faster than zlib, with output 3.8% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 2.3x faster
than libdeflate and 4.1x faster than zlib-ng, and its ratio is within 1.4% of
zlib-ng's single-stream result.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 755.6 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 274.0 ms | 3.269 | 3.876 |
| libdeflate | 6 | 153.6 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 336.6 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 89.3 ms | 3.338 | 3.795 |
| zlib | 9 | 6.85 s | 3.126 | 4.053 |
| zlib-ng | 9 | 2.02 s | 3.114 | 4.068 |
| libdeflate | 9 | 1.20 s | 3.135 | 4.040 |
| pibp, `-p 12` | 9 | 248.3 ms | 3.201 | 3.958 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 1.7x faster
than libdeflate, 3.1x faster than zlib-ng, and 8.5x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 7.4% smaller than level 6
for 1.4x the 12-thread time (2.3x at one thread).  On the screenshot the gain is
3.3% for 3.0x the 12-thread time (6.0x at one thread).  Level 6 remains the
default; level 9 is useful only when ratio matters more than encoding time.

## Auto filter search

A real-world check used 80 PNG files copied from the home directory into tmpfs
(1.41 GB of raw pixel data).  All 80 encoded and round-tripped through Pillow.

On the 74 images with at least 200 KiB of raw pixels, the default
`--filter auto` improved output size over always using Sub:

- median improvement: **8.4%**
- mean improvement: 10.5%
- best case: 1.45x smaller
- 1 of 74 files was worse than Sub; worst case was 0.2% larger

The selected strategies were None on 12 files, adaptive on 32, Up on 8, Paeth
on 20, Sub on 1, and Average on 1.  The auto path was 7.0 ms slower than
`--filter sub` per file at the median (11.7 ms mean, 35.8 ms worst).  Images
below 64 KiB of filtered data skip the search and use Sub.  Detailed strategy
counts, selection accuracy, opt-in strategies, and allocator measurements are in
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
