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
| OS | Arch Linux, kernel 7.3.11-zen1 |
| Compiler | GCC 16.2.1 |
| pibp | 0.8.1 |
| Compression | zlib-ng 2.3.3, libdeflate 1.26 (ISA-L disabled) |
| Storage | tmpfs |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Allocator | glibc malloc unless stated otherwise |
| Date | 2026-12-29 |

The test images are two real-world files: a 4130x3024 RGB photograph
(37.467 MB raw) and a 2374x1334 RGBA screenshot (12.668 MB raw), plus square
crops of the photograph.  Throughput is based on raw unfiltered pixel bytes.
Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 634.17 | 636.72 | 59.1 | 17.366 | 2.157 |
| -p 2 | 358.91 | 361.35 | 104.4 | 17.366 | 2.157 |
| -p 4 | 213.88 | 215.76 | 175.2 | 17.366 | 2.157 |
| -p 6 | 167.19 | 169.68 | 224.1 | 17.366 | 2.157 |
| -p 8 | 153.93 | 154.29 | 243.4 | 17.366 | 2.157 |
| -p 10 | 145.67 | 147.09 | 257.2 | 17.366 | 2.157 |
| -p 12 | 139.66 | 145.98 | 268.3 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 256.17 | 261.40 | 49.4 | 2.916 | 4.345 |
| -p 2 | 144.38 | 145.88 | 87.7 | 2.916 | 4.345 |
| -p 4 | 81.43 | 82.00 | 155.6 | 2.916 | 4.345 |
| -p 6 | 58.22 | 58.89 | 217.6 | 2.916 | 4.345 |
| -p 8 | 53.19 | 53.72 | 238.1 | 2.916 | 4.345 |
| -p 10 | 48.75 | 48.94 | 259.8 | 2.916 | 4.345 |
| -p 12 | 45.22 | 47.07 | 280.1 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 4.5x faster than one thread on the large image
and 5.7x on the medium image; most of the gain arrives by four to six threads.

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
| zlib | 6 | 1843.1 ms | 20.293 | 1.846 |
| zlib-ng | 6 | 561.3 ms | 20.363 | 1.840 |
| libdeflate | 6 | 469.0 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 616.0 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 136.5 ms | 20.665 | 1.813 |
| zlib | 9 | 4434.1 ms | 19.816 | 1.891 |
| zlib-ng | 9 | 1552.3 ms | 19.360 | 1.935 |
| libdeflate | 9 | 871.7 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 230.2 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 3.4x faster than libdeflate, 4.1x
faster than zlib-ng, and 13.5x faster than zlib, with output 3.8% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 3.8x faster
than libdeflate and 6.7x faster than zlib-ng; its output is 1.4% larger than
zlib-ng's single-stream result and 1.0% smaller than libdeflate's.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 757.7 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 278.1 ms | 3.269 | 3.876 |
| libdeflate | 6 | 154.6 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 282.6 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 45.9 ms | 3.338 | 3.795 |
| zlib | 9 | 6850.5 ms | 3.126 | 4.053 |
| zlib-ng | 9 | 2010.7 ms | 3.114 | 4.068 |
| libdeflate | 9 | 1185.5 ms | 3.135 | 4.041 |
| pibp, `-p 12` | 9 | 197.8 ms | 3.201 | 3.957 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 3.4x faster
than libdeflate, 6.1x faster than zlib-ng, and 16.5x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compared with PNG libraries

A separate cross-library harness measured 13 RGB/RGBA images (137.815 MB raw)
covering photographs, screenshots, gradients, pixel art, and synthetic images:
libpng 1.6.59, libspng 0.7.4, lodepng `95678a9`, stb_image/stb_image_write
`2186693`, and Wuffs `38daabf` (v0.4) against pibp 0.8.1.  libpng, libspng,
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
| libpng | 345.8 | 398.6 | 309.9 | 444.6 | 38.4 |
| libspng | 334.6 | 411.8 | 307.0 | 448.8 | 54.6 |
| lodepng | 348.0 | 396.0 | 334.8 | 411.6 | 109.1 |
| stb | 500.5 | 275.3 | 477.3 | 288.7 | 109.6 |
| wuffs | 301.9 | 456.5 | 298.5 | 461.7 | 90.8 |
| pibp, `-p 1` | 191.2 | 720.7 | 191.1 | 721.1 | 57.3 |
| pibp, `-p 0` | 197.2 | 698.7 | 40.4 | 3407.7 | 90.5 |

On generic PNGs pibp decodes 1.6x to 1.8x faster than the fastest four other
libraries even with one thread (2.6x faster than stb).  On its own multi-chunk
files the parallel decoder reaches 3408 MB/s, 4.7x faster than its
single-thread path.

### Encode

| Encoder | ms | MB/s | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 2816.1 | 48.9 | 60.907 | 2.263 | 38.4 |
| libspng | 3292.6 | 41.9 | 60.907 | 2.263 | 38.3 |
| lodepng | 2310.2 | 59.7 | 60.820 | 2.266 | 109.5 |
| stb | 4170.3 | 33.0 | 81.117 | 1.699 | 125.9 |
| pibp, `-p 1` | 1864.2 | 73.9 | 60.218 | 2.289 | 76.6 |
| pibp, `-p 0` | 283.4 | 486.3 | 60.684 | 2.271 | 85.1 |

Parallel encoding is 8.2x faster than the fastest other encoder (lodepng) and
9.9x faster than libpng; even one thread is 1.24x faster than lodepng and 1.5x
faster than libpng.  pibp's output is 0.4% smaller than libpng/libspng at
`-p 0` and 1.1% smaller at `-p 1`; stb's ratio is much worse because its
encoder emits a larger stream on these images.

### Round-trip

| Encoder | Generic ms | Generic MB/s | pibp input ms | pibp input MB/s | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 3173.8 | 43.4 | 3136.2 | 43.9 | 38.7 |
| libspng | 3630.1 | 38.0 | 3604.0 | 38.2 | 54.6 |
| lodepng | 2662.5 | 51.8 | 2639.2 | 52.2 | 121.8 |
| stb | 4646.3 | 29.7 | 4651.2 | 29.6 | 139.1 |
| pibp, `-p 1` | 2071.6 | 66.5 | 2061.7 | 66.8 | 57.3 |
| pibp, `-p 0` | 484.8 | 284.3 | 327.6 | 420.6 | 99.3 |

End to end, parallel pibp is 5.5x faster than lodepng and 6.5x faster than
libpng on generic inputs.  Reading a file pibp wrote cuts the 12-thread
round-trip from 485 to 328 ms; the other libraries gain little because they
ignore `piBP`.

### APNG decode

The harness also decoded the 186 local APNG files with pibp and Wuffs (the
other libraries do not expose animation decoding).  Wuffs decoded 185 files and
pibp decoded 181; both reject the one invalid-`tRNS` file, and pibp also
rejects four files over its 512 MiB raw frame budget.  On the 181 files both
accept, pibp took 3.35 s total wall time against 57.62 s for Wuffs (17.2x
faster), with 356 MiB peak RSS versus 86.4 MiB.  The work is not identical:
pibp decodes frame rectangles in parallel and keeps them separate, while Wuffs
blends each frame onto the full canvas in one thread.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 5.0% smaller than level 6
for 1.69x the 12-thread time (2.44x at one thread).  On the screenshot the gain
is 4.1% for 4.31x the 12-thread time (6.42x at one thread).  Level 6 remains
the default; level 9 is useful only when ratio matters more than encoding time.

## Auto filter search

A 593-file sample was drawn from a snapshot of a local PNG/APNG collection
using the 4 GiB raw target in `make-png-corpus.py`; the fixed path list is
`0PNG/png-corpus-4gib.txt`.  The sample totals 4.30 GB of raw pixel data and
includes 27 APNG files and 22 files below 64 KiB raw.  All 593 files encoded
correctly.  The collection changes over time, so the measurements describe this
fixed snapshot rather than a stable live corpus.

The default `--filter auto` improved output size over always using Sub:

- median improvement: **11.7%**
- mean improvement: 11.5%
- best case: 2.23x smaller
- 11 of 593 files were worse than Sub; worst case was 5.9% larger

The selected strategies were None on 208 files, MinSum on 184, Paeth on 87,
Up on 62, Sub on 42, and Average on 10.  The search matched the best of the six
fixed/heuristic strategies on 383 of the 593 files.  The auto path was 0.8 ms
slower than `--filter sub` per file at the median (1.4 ms mean, 15.0 ms worst).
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
