# Benchmarks

Single-machine measurements for the parallel encoder.  All times include PNG
decoding, unfiltering, row filtering, compression, and writing the output file;
they are not compression-only numbers.

This page covers results that matter when using `pibp`: throughput, ratio,
thread scaling, compression level, and comparison with other encoders.  The
measurements used to choose the chunk-size, cutoff, and filter-search defaults
are in [`benchmarks-dev.md`](benchmarks-dev.md).  Parallel `piBP` decoding uses
the bundled `include/pidb.h` engine; see
[`pidb-integration.md`](pidb-integration.md).

## Setup

| Item | Value |
| --- | --- |
| CPU | AMD Ryzen 5 5600, 6 cores / 12 threads, 32 MiB L3 |
| Memory | 31 GiB |
| OS | Arch Linux, kernel 7.3.8-zen1 |
| Compiler | GCC 16.2.1 |
| pibp | 0.7.2 |
| Compression | zlib-ng 2.3.3, libdeflate 1.26 |
| Storage | tmpfs |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Allocator | glibc malloc unless stated otherwise |
| Date | 2026-12-21 |

The test images are two real-world files: a 4130x3024 RGB photograph
(37.467 MB raw) and a 2374x1334 RGBA screenshot (12.668 MB raw), plus square
crops of the photograph.  Throughput is based on raw unfiltered pixel bytes.
Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 630.55 | 637.24 | 59.4 | 17.366 | 2.157 |
| -p 2 | 367.20 | 367.91 | 102.0 | 17.366 | 2.157 |
| -p 4 | 224.13 | 226.18 | 167.2 | 17.366 | 2.157 |
| -p 6 | 183.29 | 183.55 | 204.4 | 17.366 | 2.157 |
| -p 8 | 171.35 | 174.51 | 218.7 | 17.366 | 2.157 |
| -p 10 | 156.28 | 158.94 | 239.7 | 17.366 | 2.157 |
| -p 12 | 160.76 | 163.88 | 233.1 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 258.10 | 260.12 | 49.1 | 2.916 | 4.345 |
| -p 2 | 144.59 | 146.62 | 87.6 | 2.916 | 4.345 |
| -p 4 | 84.71 | 86.83 | 149.5 | 2.916 | 4.345 |
| -p 6 | 62.96 | 66.70 | 201.2 | 2.916 | 4.345 |
| -p 8 | 58.02 | 58.50 | 218.3 | 2.916 | 4.345 |
| -p 10 | 53.31 | 54.67 | 237.6 | 2.916 | 4.345 |
| -p 12 | 50.92 | 54.66 | 248.8 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 3.9x faster than one thread on the large image
and 5.1x on the medium image; most of the gain arrives by four to six threads.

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
| zlib | 6 | 1842.2 ms | 20.293 | 1.846 |
| zlib-ng | 6 | 563.9 ms | 20.363 | 1.840 |
| libdeflate | 6 | 474.3 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 602.4 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 157.4 ms | 20.665 | 1.813 |
| zlib | 9 | 4450.7 ms | 19.816 | 1.891 |
| zlib-ng | 9 | 1556.2 ms | 19.360 | 1.935 |
| libdeflate | 9 | 871.3 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 257.5 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 3.0x faster than libdeflate, 3.6x
faster than zlib-ng, and 11.7x faster than zlib, with output 3.9% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 3.4x faster
than libdeflate and 6.0x faster than zlib-ng; its output is within 1.4% of
zlib-ng's single-stream result and 1.0% smaller than libdeflate's.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 765.4 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 273.8 ms | 3.269 | 3.876 |
| libdeflate | 6 | 156.9 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 282.7 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 55.3 ms | 3.338 | 3.795 |
| zlib | 9 | 6845.3 ms | 3.126 | 4.053 |
| zlib-ng | 9 | 2002.4 ms | 3.114 | 4.068 |
| libdeflate | 9 | 1191.8 ms | 3.135 | 4.041 |
| pibp, `-p 12` | 9 | 225.8 ms | 3.201 | 3.958 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 2.8x faster
than libdeflate, 5.0x faster than zlib-ng, and 13.8x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 7.4% smaller than level 6
for 1.7x the 12-thread time (2.6x at one thread).  On the screenshot the gain is
3.3% for 4.6x the 12-thread time (7.2x at one thread).  Level 6 remains the
default; level 9 is useful only when ratio matters more than encoding time.

## Auto filter search

A 569-file sample was drawn deterministically from a snapshot of a local
PNG/APNG collection (4,581 candidates, 34.55 GB raw) using the 4 GiB raw target
in `make-png-corpus.py`.  The sample totals 4.30 GB of raw pixel data and
includes 25 APNG files and 19 files below 64 KiB raw.  All 569 files encoded
correctly.  The collection changes over time, so the measurements describe this
fixed snapshot rather than a stable live corpus.

The default `--filter auto` improved output size over always using Sub:

- median improvement: **9.9%**
- mean improvement: 10.6%
- best case: 1.83x smaller
- 14 of 569 files were worse than Sub; worst case was 13.2% larger

The selected strategies were None on 181 files, MinSum on 180, Up on 56, Paeth
on 91, Sub on 45, and Average on 16.  The search matched the best of the six
fixed/heuristic strategies on 352 of the 569 files.  The auto path was 0.8 ms
slower than `--filter sub` per file at the median (1.3 ms mean, 14.7 ms worst).
Images below 64 KiB of filtered data skip the search and use Sub.
Detailed strategy counts, selection accuracy, opt-in strategies, and allocator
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
