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
| pibp | 0.7.3 |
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
| -p 1 | 629.98 | 631.49 | 59.5 | 17.366 | 2.157 |
| -p 2 | 363.13 | 367.86 | 103.2 | 17.366 | 2.157 |
| -p 4 | 226.19 | 227.62 | 165.6 | 17.366 | 2.157 |
| -p 6 | 177.46 | 183.53 | 211.1 | 17.366 | 2.157 |
| -p 8 | 173.57 | 174.58 | 215.9 | 17.366 | 2.157 |
| -p 10 | 158.86 | 159.09 | 235.9 | 17.366 | 2.157 |
| -p 12 | 157.68 | 166.05 | 237.6 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 259.24 | 266.00 | 48.9 | 2.916 | 4.345 |
| -p 2 | 148.36 | 151.44 | 85.4 | 2.916 | 4.345 |
| -p 4 | 86.64 | 87.62 | 146.2 | 2.916 | 4.345 |
| -p 6 | 63.72 | 64.81 | 198.8 | 2.916 | 4.345 |
| -p 8 | 58.42 | 59.64 | 216.8 | 2.916 | 4.345 |
| -p 10 | 53.72 | 55.10 | 235.8 | 2.916 | 4.345 |
| -p 12 | 52.78 | 56.16 | 240.0 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 4.0x faster than one thread on the large image
and 4.9x on the medium image; most of the gain arrives by four to six threads.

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
| zlib | 6 | 1842.7 ms | 20.293 | 1.846 |
| zlib-ng | 6 | 555.0 ms | 20.363 | 1.840 |
| libdeflate | 6 | 463.3 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 601.3 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 154.0 ms | 20.665 | 1.813 |
| zlib | 9 | 4466.5 ms | 19.816 | 1.891 |
| zlib-ng | 9 | 1572.0 ms | 19.360 | 1.935 |
| libdeflate | 9 | 898.4 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 255.9 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 3.0x faster than libdeflate, 3.6x
faster than zlib-ng, and 12.0x faster than zlib, with output 3.9% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 3.5x faster
than libdeflate and 6.1x faster than zlib-ng; its output is within 1.4% of
zlib-ng's single-stream result and 1.0% smaller than libdeflate's.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 769.4 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 278.1 ms | 3.269 | 3.876 |
| libdeflate | 6 | 157.0 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 286.8 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 54.7 ms | 3.338 | 3.795 |
| zlib | 9 | 6830.6 ms | 3.126 | 4.053 |
| zlib-ng | 9 | 1986.8 ms | 3.114 | 4.068 |
| libdeflate | 9 | 1184.2 ms | 3.135 | 4.041 |
| pibp, `-p 12` | 9 | 238.3 ms | 3.201 | 3.957 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 2.9x faster
than libdeflate, 5.1x faster than zlib-ng, and 14.1x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compared with PNG libraries

A separate cross-library harness measured 13 RGB/RGBA images (137.815 MB raw)
covering photographs, screenshots, gradients, pixel art, and synthetic images:
libpng 1.6.59, libspng 0.7.4, lodepng `95678a9`, stb_image/stb_image_write
`2186693`, and Wuffs `38daabf` (v0.4) against pibp 0.7.3.  libpng, libspng,
and lodepng were built against zlib-ng 2.3.3; lodepng used custom zlib-ng
`compress2()`/`inflate()` hooks while keeping its own PNG filters.  stb and
Wuffs use their built-in DEFLATE implementations and cannot be swapped to
zlib-ng.  pibp used `-b 128 -l 6` with the default auto filter.

Times are the sum of per-file best times (decode best of five, encode and
round-trip best of three).  Decode includes file read and decode; encode starts
from preloaded raw pixels and writes the output file; round-trip includes input
read, decode, encode, and write.  pibp's atomic temp-file/fsync write is
included.  Peak RSS is the maximum child RSS over the set.  The pibp input
columns decode files that pibp wrote (`--no-palette`, multi-chunk with `piBP`),
so only pibp uses its parallel `piBP` decoder; the other libraries decode the
same files as ordinary PNGs.  pibp's `-p 1` row is the single-thread comparison;
`-p 0` uses all 12 logical CPUs.  The automatic filter sample is smaller with
one thread, so `-p 0` and `-p 1` differ slightly in output size.

### Decode

| Decoder | Generic ms | Generic MB/s | pibp input ms | pibp input MB/s | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 349.8 | 394.0 | 307.7 | 447.9 | 38.5 |
| libspng | 340.5 | 404.7 | 304.2 | 453.0 | 54.6 |
| lodepng | 353.1 | 390.3 | 333.8 | 412.8 | 109.2 |
| stb | 506.1 | 272.3 | 473.2 | 291.3 | 109.6 |
| wuffs | 308.3 | 446.9 | 295.5 | 466.3 | 90.9 |
| pibp, `-p 1` | 193.5 | 712.2 | 188.0 | 733.0 | 68.9 |
| pibp, `-p 0` | 198.9 | 693.0 | 40.8 | 3375.5 | 90.6 |

On generic PNGs pibp decodes 1.6x to 1.8x faster than the other libraries even
with one thread.  On its own multi-chunk files the parallel decoder reaches
3375 MB/s, 4.6x faster than its single-thread path.

### Encode

| Encoder | ms | MB/s | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 2831.2 | 48.7 | 60.907 | 2.263 | 38.4 |
| libspng | 3310.6 | 41.6 | 60.907 | 2.263 | 38.4 |
| lodepng | 2319.3 | 59.4 | 60.820 | 2.266 | 109.7 |
| stb | 4214.7 | 32.7 | 81.117 | 1.699 | 125.3 |
| pibp, `-p 1` | 1861.7 | 74.0 | 60.218 | 2.289 | 76.6 |
| pibp, `-p 0` | 358.3 | 384.6 | 60.684 | 2.271 | 85.1 |

Parallel encoding is 6.5x faster than the fastest other encoder (lodepng) and
7.9x faster than libpng; even one thread is 1.25x faster than lodepng and 1.5x
faster than libpng.  pibp's output is 0.2-0.4% smaller than libpng/libspng at
`-p 0` and 1.0-1.1% smaller at `-p 1`; stb's ratio is much worse because its
encoder emits a larger stream on these images.

### Round-trip

| Encoder | Generic ms | Generic MB/s | pibp input ms | pibp input MB/s | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 3191.9 | 43.2 | 3164.9 | 43.5 | 38.6 |
| libspng | 3661.9 | 37.6 | 3664.8 | 37.6 | 54.6 |
| lodepng | 2655.5 | 51.9 | 2647.1 | 52.1 | 121.9 |
| stb | 4662.9 | 29.6 | 4663.9 | 29.5 | 139.1 |
| pibp, `-p 1` | 2045.8 | 67.4 | 2060.3 | 66.9 | 57.0 |
| pibp, `-p 0` | 558.3 | 246.8 | 405.3 | 340.0 | 98.8 |

End to end, parallel pibp is 4.8x faster than lodepng and 5.7x faster than
libpng on generic inputs.  Reading a file pibp wrote cuts the 12-thread
round-trip from 558 to 405 ms; the other libraries gain little because they
ignore `piBP`.

### APNG decode

The harness also decoded the 186 local APNG files with pibp and Wuffs (the
other libraries do not expose animation decoding).  Wuffs decoded 185 files and
pibp decoded 181; both reject the one invalid-`tRNS` file, and pibp also
rejects four files over its 512 MiB raw frame budget.  On the 181 files both
accept, pibp took 3.56 s total wall time against 57.75 s for Wuffs (16.2x
faster), with 356 MiB peak RSS versus 86.7 MiB.  The work is not identical:
pibp decodes frame rectangles in parallel and keeps them separate, while Wuffs
blends each frame onto the full canvas in one thread.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 7.4% smaller than level 6
for 1.7x the 12-thread time (2.6x at one thread).  On the screenshot the gain is
3.3% for 4.2x the 12-thread time (7.1x at one thread).  Level 6 remains the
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
fixed/heuristic strategies on 352 of the 569 files.  The auto path was 1.1 ms
slower than `--filter sub` per file at the median (2.0 ms mean, 17.1 ms worst).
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
