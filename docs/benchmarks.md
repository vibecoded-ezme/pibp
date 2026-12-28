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
| pibp | 0.8.0 |
| Compression | zlib-ng 2.3.3, libdeflate 1.26 (ISA-L disabled) |
| Storage | tmpfs |
| Repetitions | five measured runs; best wall time |
| Level | 6 unless stated otherwise |
| Filter | auto (the default) |
| Threads | `-p 0` (12 logical CPUs) unless stated otherwise |
| Allocator | glibc malloc unless stated otherwise |
| Date | 2026-12-28 |

The test images are two real-world files: a 4130x3024 RGB photograph
(37.467 MB raw) and a 2374x1334 RGBA screenshot (12.668 MB raw), plus square
crops of the photograph.  Throughput is based on raw unfiltered pixel bytes.
Ratio is raw bytes divided by output file size.

## Thread scaling

128 KiB chunks, level 6.

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 629.75 | 638.63 | 59.5 | 17.366 | 2.157 |
| -p 2 | 352.17 | 355.38 | 106.4 | 17.366 | 2.157 |
| -p 4 | 209.01 | 209.61 | 179.3 | 17.366 | 2.157 |
| -p 6 | 163.10 | 163.81 | 229.7 | 17.366 | 2.157 |
| -p 8 | 150.10 | 157.60 | 249.6 | 17.366 | 2.157 |
| -p 10 | 141.18 | 143.47 | 265.4 | 17.366 | 2.157 |
| -p 12 | 135.34 | 137.10 | 276.8 | 17.366 | 2.157 |

### 2374x1334 RGBA, 12.668 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -p 1 | 255.52 | 256.54 | 49.6 | 2.916 | 4.345 |
| -p 2 | 142.75 | 143.65 | 88.7 | 2.916 | 4.345 |
| -p 4 | 80.59 | 81.03 | 157.2 | 2.916 | 4.345 |
| -p 6 | 58.72 | 59.39 | 215.7 | 2.916 | 4.345 |
| -p 8 | 52.58 | 53.18 | 240.9 | 2.916 | 4.345 |
| -p 10 | 47.81 | 48.12 | 265.0 | 2.916 | 4.345 |
| -p 12 | 44.76 | 45.80 | 283.0 | 2.916 | 4.345 |

Scaling is sublinear because decoding, filter selection, and file I/O are partly
sequential.  The 12-thread run is 4.7x faster than one thread on the large image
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
| zlib | 6 | 1838.9 ms | 20.293 | 1.846 |
| zlib-ng | 6 | 557.3 ms | 20.363 | 1.840 |
| libdeflate | 6 | 471.4 ms | 19.899 | 1.883 |
| pibp, `-p 1` | 6 | 609.2 ms | 20.665 | 1.813 |
| pibp, `-p 12` | 6 | 133.4 ms | 20.665 | 1.813 |
| zlib | 9 | 4426.9 ms | 19.816 | 1.891 |
| zlib-ng | 9 | 1548.8 ms | 19.360 | 1.935 |
| libdeflate | 9 | 872.0 ms | 19.823 | 1.890 |
| pibp, `-p 12` | 9 | 229.0 ms | 19.623 | 1.909 |

At level 6 the parallel encoder is about 3.5x faster than libdeflate, 4.2x
faster than zlib-ng, and 13.8x faster than zlib, with output 3.8% larger than
libdeflate and 1.5% larger than zlib-ng.  At level 9 it is about 3.8x faster
than libdeflate and 6.8x faster than zlib-ng; its output is within 1.4% of
zlib-ng's single-stream result and 1.0% smaller than libdeflate's.

### 2374x1334 RGBA, 12.668 MB raw

| Encoder | Level | Time | Compressed MB | Ratio |
| --- | ---: | ---: | ---: | ---: |
| zlib | 6 | 757.6 ms | 3.329 | 3.806 |
| zlib-ng | 6 | 277.3 ms | 3.269 | 3.876 |
| libdeflate | 6 | 154.8 ms | 3.358 | 3.773 |
| pibp, `-p 1` | 6 | 281.1 ms | 3.338 | 3.795 |
| pibp, `-p 12` | 6 | 46.1 ms | 3.338 | 3.795 |
| zlib | 9 | 6854.1 ms | 3.126 | 4.053 |
| zlib-ng | 9 | 2031.4 ms | 3.114 | 4.068 |
| libdeflate | 9 | 1206.3 ms | 3.135 | 4.041 |
| pibp, `-p 12` | 9 | 194.7 ms | 3.201 | 3.957 |

On the RGBA screenshot the sequential PNG decode is a larger fraction of the
end-to-end time.  At level 6 the parallel encoder is still about 3.4x faster
than libdeflate, 6.0x faster than zlib-ng, and 16.4x faster than zlib; its
output is slightly smaller than libdeflate and 2.1% larger than zlib-ng.

## Compared with PNG libraries

A separate cross-library harness measured 13 RGB/RGBA images (137.815 MB raw)
covering photographs, screenshots, gradients, pixel art, and synthetic images:
libpng 1.6.59, libspng 0.7.4, lodepng `95678a9`, stb_image/stb_image_write
`2186693`, and Wuffs `38daabf` (v0.4) against pibp 0.8.0.  libpng, libspng,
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
| libpng | 347.9 | 396.2 | 309.1 | 445.9 | 38.4 |
| libspng | 336.2 | 409.9 | 304.7 | 452.3 | 54.8 |
| lodepng | 350.4 | 393.3 | 337.5 | 408.4 | 109.1 |
| stb | 503.1 | 273.9 | 480.6 | 286.8 | 110.2 |
| wuffs | 303.6 | 454.0 | 300.7 | 458.3 | 90.6 |
| pibp, `-p 1` | 191.2 | 721.0 | 190.2 | 724.8 | 69.0 |
| pibp, `-p 0` | 196.7 | 700.6 | 40.6 | 3398.0 | 90.5 |

On generic PNGs pibp decodes 1.6x to 1.8x faster than the fastest four other
libraries even with one thread (2.6x faster than stb).  On its own multi-chunk
files the parallel decoder reaches 3398 MB/s, 4.7x faster than its
single-thread path.

### Encode

| Encoder | ms | MB/s | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 2837.0 | 48.6 | 60.907 | 2.263 | 38.5 |
| libspng | 3320.3 | 41.5 | 60.907 | 2.263 | 38.3 |
| lodepng | 2317.7 | 59.5 | 60.820 | 2.266 | 109.7 |
| stb | 4202.1 | 32.8 | 81.117 | 1.699 | 126.0 |
| pibp, `-p 1` | 1866.4 | 73.8 | 60.218 | 2.289 | 76.6 |
| pibp, `-p 0` | 277.5 | 496.6 | 60.684 | 2.271 | 84.6 |

Parallel encoding is 8.4x faster than the fastest other encoder (lodepng) and
10.2x faster than libpng; even one thread is 1.24x faster than lodepng and 1.5x
faster than libpng.  pibp's output is 0.4% smaller than libpng/libspng at
`-p 0` and 1.1% smaller at `-p 1`; stb's ratio is much worse because its
encoder emits a larger stream on these images.

### Round-trip

| Encoder | Generic ms | Generic MB/s | pibp input ms | pibp input MB/s | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| libpng | 3167.7 | 43.5 | 3136.5 | 43.9 | 38.5 |
| libspng | 3636.9 | 37.9 | 3632.3 | 37.9 | 54.6 |
| lodepng | 2643.1 | 52.1 | 2646.8 | 52.1 | 122.0 |
| stb | 4639.6 | 29.7 | 4650.6 | 29.6 | 139.0 |
| pibp, `-p 1` | 2044.6 | 67.4 | 2055.4 | 67.0 | 57.2 |
| pibp, `-p 0` | 478.2 | 288.2 | 326.1 | 422.7 | 98.8 |

End to end, parallel pibp is 5.5x faster than lodepng and 6.6x faster than
libpng on generic inputs.  Reading a file pibp wrote cuts the 12-thread
round-trip from 478 to 326 ms; the other libraries gain little because they
ignore `piBP`.

### APNG decode

The harness also decoded the 186 local APNG files with pibp and Wuffs (the
other libraries do not expose animation decoding).  Wuffs decoded 185 files and
pibp decoded 181; both reject the one invalid-`tRNS` file, and pibp also
rejects four files over its 512 MiB raw frame budget.  On the 181 files both
accept, pibp took 3.38 s total wall time against 57.64 s for Wuffs (17.1x
faster), with 356 MiB peak RSS versus 86.6 MiB.  The work is not identical:
pibp decodes frame rectangles in parallel and keeps them separate, while Wuffs
blends each frame onto the full canvas in one thread.

## Compression level

Level 9 improves ratio but costs more time, and the penalty depends on the
image.  On the large photograph it produces an output 5.0% smaller than level 6
for 1.72x the 12-thread time (2.50x at one thread).  On the screenshot the gain
is 4.1% for 4.22x the 12-thread time (6.43x at one thread).  Level 6 remains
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
fixed/heuristic strategies on 383 of the 593 files.  The auto path was 1.3 ms
slower than `--filter sub` per file at the median (2.1 ms mean, 13.1 ms worst).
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
