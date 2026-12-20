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
| pibp | 0.7.1 |
| Compression | zlib-ng 2.3.3, libdeflate 1.26 |
| Storage | tmpfs |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Allocator | glibc malloc unless stated otherwise |
| Date | 2026-12-20 |

The test images are two real-world files: a 4130x3024 RGB photograph
(37.467 MB raw) and a 2374x1334 RGBA screenshot (12.668 MB raw), plus square
crops of the photograph.  Throughput is based on raw unfiltered pixel bytes.
Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 629.87 | 639.55 | 59.5 | 17.366 | 2.157 |
| -p 2 | 362.35 | 370.05 | 103.4 | 17.366 | 2.157 |
| -p 4 | 224.69 | 226.67 | 166.8 | 17.366 | 2.157 |
| -p 6 | 179.21 | 188.39 | 209.1 | 17.366 | 2.157 |
| -p 8 | 170.73 | 171.59 | 219.4 | 17.366 | 2.157 |
| -p 10 | 157.14 | 158.31 | 238.4 | 17.366 | 2.157 |
| -p 12 | 163.22 | 164.51 | 229.6 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 261.55 | 262.84 | 48.4 | 2.916 | 4.345 |
| -p 2 | 149.18 | 151.58 | 84.9 | 2.916 | 4.345 |
| -p 4 | 84.98 | 86.11 | 149.1 | 2.916 | 4.345 |
| -p 6 | 63.00 | 64.77 | 201.1 | 2.916 | 4.345 |
| -p 8 | 58.13 | 58.39 | 217.9 | 2.916 | 4.345 |
| -p 10 | 52.88 | 55.27 | 239.5 | 2.916 | 4.345 |
| -p 12 | 50.42 | 56.97 | 251.2 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 3.9x faster than one thread on the large image
and 5.2x on the medium image; most of the gain arrives by four to six threads.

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
| zlib | 6 | 1825.2 ms | 20.293 | 1.846 |
| zlib-ng | 6 | 559.7 ms | 20.363 | 1.840 |
| libdeflate | 6 | 465.1 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 600.7 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 156.4 ms | 20.665 | 1.813 |
| zlib | 9 | 4398.5 ms | 19.816 | 1.891 |
| zlib-ng | 9 | 1586.0 ms | 19.360 | 1.935 |
| libdeflate | 9 | 891.4 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 266.0 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 3.0x faster than libdeflate, 3.6x
faster than zlib-ng, and 11.7x faster than zlib, with output 3.9% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 3.4x faster
than libdeflate and 6.0x faster than zlib-ng; its output is within 1.4% of
zlib-ng's single-stream result and 1.0% smaller than libdeflate's.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 760.5 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 274.0 ms | 3.269 | 3.876 |
| libdeflate | 6 | 151.3 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 280.4 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 50.4 ms | 3.338 | 3.795 |
| zlib | 9 | 6782.6 ms | 3.126 | 4.053 |
| zlib-ng | 9 | 1995.3 ms | 3.114 | 4.068 |
| libdeflate | 9 | 1197.0 ms | 3.135 | 4.041 |
| pibp, `-p 12` | 9 | 216.5 ms | 3.201 | 3.958 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 3.0x faster
than libdeflate, 5.4x faster than zlib-ng, and 15.1x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 7.4% smaller than level 6
for 1.7x the 12-thread time (2.6x at one thread).  On the screenshot the gain is
3.3% for 4.4x the 12-thread time (7.0x at one thread).  Level 6 remains the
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
fixed/heuristic strategies on 352 of the 569 files.  The auto path was 0.9 ms
slower than `--filter sub` per file at the median (2.1 ms mean, 18.9 ms worst).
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
