# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.8.0, zlib-ng 2.3.3, libdeflate 1.26, five measured runs with
the best wall time, level 6, `--filter auto`, and `-p 0` (12 logical CPUs)
unless stated otherwise.  The test images are the 4130x3024 RGB photograph and
its square crops described in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 124.43 | 129.85 | 301.1 | 19.801 | 1.892 |
| -b 64 | 131.93 | 132.80 | 284.0 | 18.216 | 2.057 |
| -b 128 | 136.57 | 138.04 | 274.3 | 17.366 | 2.157 |
| -b 256 | 140.60 | 141.88 | 266.5 | 17.050 | 2.198 |
| -b 512 | 144.31 | 146.35 | 259.6 | 16.850 | 2.224 |
| -b 1024 | 152.88 | 160.26 | 245.1 | 16.752 | 2.237 |
| -b 2048 | 162.45 | 165.97 | 230.6 | 16.731 | 2.239 |
| -b 4096 | 179.91 | 180.87 | 208.3 | 16.706 | 2.243 |

Speed stays within about 16% from 32 KiB to 512 KiB (124 to 144 ms), while
ratio improves with larger chunks.  32 KiB is 9.8% faster than the default
128 KiB but produces 14.0% more output (19.801 vs 17.366 MB).  128 KiB produces
3.1% more output than 512 KiB (17.366 vs 16.850 MB).  512 KiB to 1 MiB are
worth using when ratio matters more than throughput.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 6.00 | 6.18 | 131.1 | 0.331 | 2.377 |
| -b 64 | 6.80 | 7.26 | 115.6 | 0.321 | 2.453 |
| -b 128 | 8.08 | 8.17 | 97.4 | 0.314 | 2.502 |
| -b 256 | 10.85 | 11.19 | 72.5 | 0.311 | 2.527 |
| -b 512 | 16.77 | 17.12 | 46.9 | 0.310 | 2.533 |
| -b 1024 | 15.25 | 15.74 | 51.6 | 0.295 | 2.669 |
| -b 2048 | 15.38 | 15.66 | 51.1 | 0.295 | 2.669 |
| -b 4096 | 15.32 | 15.43 | 51.3 | 0.295 | 2.669 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 46.9 MB/s.  128 KiB keeps all cores busy at 97.4 MB/s and produces
1.3% more output than 512 KiB (0.314 vs 0.310 MB).  32 KiB is faster at
6.00 ms than 128 KiB at 8.08 ms but produces 5.4% more output.  At 1 MiB and
larger the image fits in one libdeflate stream, which is faster and smaller
than the multi-chunk path.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 17.48 | 17.55 | 179.9 | 1.478 | 2.128 |
| -b 64 | 18.19 | 18.32 | 172.9 | 1.405 | 2.238 |
| -b 128 | 18.19 | 18.53 | 173.0 | 1.361 | 2.312 |
| -b 256 | 19.24 | 19.47 | 163.5 | 1.344 | 2.341 |
| -b 512 | 22.00 | 22.29 | 143.0 | 1.333 | 2.360 |
| -b 1024 | 32.32 | 32.69 | 97.3 | 1.326 | 2.372 |
| -b 2048 | 46.90 | 47.85 | 67.1 | 1.324 | 2.376 |
| -b 4096 | 52.14 | 52.98 | 60.3 | 1.244 | 2.529 |

128 KiB is 20.9% faster than 512 KiB while producing 2.1% more output; 1 MiB
takes 77.7% longer and produces 2.6% less output than 128 KiB.  At 4 MiB the
whole image fits in one libdeflate stream, which is smaller than any
multi-chunk size.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 50.77 | 51.49 | 247.9 | 6.931 | 1.815 |
| -b 64 | 55.68 | 56.78 | 226.0 | 6.572 | 1.914 |
| -b 128 | 54.90 | 55.28 | 229.2 | 6.411 | 1.963 |
| -b 256 | 57.07 | 57.72 | 220.5 | 6.318 | 1.992 |
| -b 512 | 58.41 | 60.28 | 215.4 | 6.283 | 2.003 |
| -b 1024 | 61.60 | 63.64 | 204.3 | 6.261 | 2.010 |
| -b 2048 | 74.71 | 77.09 | 168.4 | 6.251 | 2.013 |
| -b 4096 | 102.87 | 103.61 | 122.3 | 6.246 | 2.015 |

The default is **128 KiB**.  It keeps medium images parallel and is within
about 1-2% of the 512 KiB output on the 512-2048 crops, at a cost of about 3%
more output on the large detailed photograph.  Use a larger `-b` when ratio
matters more than throughput.

## Single-shot cutoff

Comparison of one compressed chunk (`--cutoff 131072`, single-threaded) with
the chunked path (`-b 64 --cutoff 0`) for square crops.  The chunked path uses
12 threads for the automatic case.

| Image | Raw MB | One-shot ms | Chunked 1T ms | Chunked auto ms | Speedup |
| --- | ---: | ---: | ---: | ---: | ---: |
| 128x128 | 0.049 | 1.97 | 1.94 | 1.97 | 1.00x |
| 256x256 | 0.197 | 5.59 | 9.08 | 4.17 | 1.34x |
| 512x512 | 0.786 | 15.03 | 21.52 | 6.47 | 2.32x |
| 1024x1024 | 3.146 | 52.27 | 61.46 | 18.49 | 2.83x |
| 2048x2048 | 12.583 | 189.63 | 205.42 | 52.09 | 3.64x |

At 128x128 the one-shot and chunked paths are within noise.  By 256x256 the
chunked auto path is 1.34x faster, and the advantage grows to 2.3-3.6x for the
larger crops.  The one-shot libdeflate stream also produces 3.9% to 11.5%
smaller output on the 256-2048 crops, so the default cutoff is a speed choice;
it remains **128 KiB** of filtered data, matching the default chunk size.

## Compression backends

libdeflate handles the complete-stream paths: forced single-stream encoding,
APNG frames, `piBP` chunk decompression, buffered small-image PNG decode, and
CRC-32/Adler-32.  zlib-ng provides the streaming API used by the
independent-chunk encoder, `--interlace` single-stream encoding, and streaming
PNG decode.  Parallel `piBP` decoding uses the bundled `include/pidb.h` engine
(`src/pidb_impl.cpp`); see [`pidb-integration.md`](pidb-integration.md).

Measured on the 593-file sample (4.30 GB raw; all 593 files encoded) with
`-b 128 -p 0 -l 6`, best of two runs per file.  Times are the sum of per-file
wall time; CPU is child user+sys time; RSS is the per-process peak.
Single-stream numbers use `--cutoff 131072`; the `piBP` row runs pibp on
multi-chunk output so the parallel decoder is used.

| Mode | Wall | CPU | MB/s wall | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| default multi-chunk | 13.78 s | 83.31 s | 312.0 | 751.333 | 5.724 | 403.7 |
| forced single stream | 37.61 s | 58.52 s | 114.3 | 745.494 | 5.768 | 420.0 |
| `piBP` decode | 11.44 s | 84.19 s | 375.9 | 751.333 | 5.724 | 407.7 |

The forced single stream is 2.73x slower in wall time than the parallel
default but uses 29.8% less CPU and produces 0.78% smaller output overall.
Per file, single-stream output was smaller on 450 files, identical on 30, and
larger on 113:

| Raw size | Files | Default ms | Single ms | Single/default | Output vs default |
| --- | ---: | ---: | ---: | ---: | ---: |
| <1 MB | 88 | 330 | 447 | 1.35x | -0.621% |
| 1-5 MB | 162 | 3,249 | 5,501 | 1.69x | +1.762% |
| 5-20 MB | 308 | 6,666 | 19,330 | 2.90x | -2.206% |
| 20+ MB | 35 | 3,538 | 12,334 | 3.49x | -0.769% |
| **Total** | **593** | **13,783** | **37,612** | **2.73x** | **-0.777%** |

The `piBP` decode path was 17.0% faster end-to-end than encoding the original
PNG, with nearly the same CPU and identical output.  The peak RSS values are
set by a 4K multi-frame APNG whose decoded frames coexist with parallel
frame decode/encode work buffers.

### APNG files

The 593-file sample contains 27 APNG files, so all 186 local APNG files were
also measured separately: 186 files, 17.82 GB of raw pixels including frames
and 10,837 non-default animation frames.  Five files were rejected: four
exceed the 512 MiB raw APNG budget and one has an invalid `tRNS` chunk.  The
181 successful files total 13.19 GB raw (0.73 GB default image, 12.47 GB frame
data) and 9,810 frames.

Measured with `-b 128 -p 0 -l 6`, best of two runs per file:

| Backend | Wall | CPU | MB/s wall | MB/s CPU | Output MB | Ratio | Peak RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| libdeflate | 18.19 s | 118.80 s | 725.3 | 111.1 | 1151.521 | 11.459 | 877.7 |

Parallel frame encoding with per-worker libdeflate compressors reduces the
13.19 GB of frame work to 18.19 s wall time (6.5 cores average) while leaving
the output size unchanged.  Peak RSS is dominated by the largest animation's
decoded frames and the concurrent frame-encoding work buffers.  The 100+ MB
files account for roughly half of the wall time:

| Raw size | Files | Wall s | Output MB |
| --- | ---: | ---: | ---: |
| <1 MB | 6 | 0.02 | 0.585 |
| 1-10 MB | 31 | 0.47 | 24.620 |
| 10-100 MB | 105 | 8.97 | 640.218 |
| 100+ MB | 39 | 8.73 | 486.097 |
| **Total** | **181** | **18.19** | **1151.521** |

## zlib implementation comparison

Both zlib-compatible providers were measured with `libdeflate` disabled
(`PIBP_DEFLATE_LIBDEFLATE=OFF`) so that one-shot compression/decompression,
streaming compression/decompression, filter trials, and checksums all used the
same zlib implementation.  The builds were GCC 16.2.1 Release on the same
machine, using system upstream zlib 1.4 and zlib-ng 2.3.3 in compatibility
mode.  The images were a synthetic 1024x1024 RGB image (3.146 MB raw), a
stored 1536x1536 RGB PNG (7.08 MB compressed to exercise streaming decode), a
2-frame 512x512 RGBA APNG, and a 1536x1536 RGB `piBP` file.  Times are best of
five end-to-end CLI runs (peak RSS in parentheses) or best of five API
`pibp_read_info()` decodes over preloaded memory input for the read-only rows.
Output sizes differ between implementations; both outputs were validated by the
full test suite.

| Workload | zlib-ng | upstream zlib | zlib-ng speedup |
| --- | ---: | ---: | ---: |
| 1024x1024 one-shot encode, `-p 1` | 8.40 ms (14.5 MiB) | 19.70 ms (14.3 MiB) | 2.3x |
| 1024x1024 streaming encode, `-p 1` | 6.56 ms (8.1 MiB) | 16.85 ms (8.0 MiB) | 2.6x |
| 1024x1024 streaming encode, `-p 4` | 5.05 ms (10.5 MiB) | 9.55 ms (10.0 MiB) | 1.9x |
| 1024x1024 `--filter sub`, `-p 4` | 4.54 ms | 7.79 ms | 1.7x |
| 1024x1024 interlaced encode, `-p 4` | 46.55 ms (20.8 MiB) | 87.41 ms (19.1 MiB) | 1.9x |
| APNG encode, `-p 4` | 6.13 ms | 10.59 ms | 1.7x |
| Stored PNG streaming decode+encode, `-p 4` | 41.39 ms (14.7 MiB) | 111.47 ms (14.1 MiB) | 2.7x |
| 1024x1024 buffered decode | 0.827 ms | 2.107 ms | 2.5x |
| Stored PNG streaming decode | 0.877 ms | 3.699 ms | 4.2x |
| 1536x1536 `piBP` decode | 2.411 ms | 3.979 ms | 1.7x |
| APNG decode | 0.733 ms | 1.638 ms | 2.2x |

On this machine and these inputs zlib-ng is faster in every measured case,
with the largest gain on weakly compressed/stored PNG streaming decompression
(4.2x) and stored PNG decode+encode (2.7x), followed by single-threaded encode
and buffered decode (2.3-2.6x).  This is an observation about the tested
implementations, not a required selection priority; both providers implement
the same generic backend operations and produce valid, interoperable DEFLATE
streams.

## Filter search

The automatic filter mode samples boundary rows from chunks spread across the
image plus a few contiguous blocks, compresses the sample with each candidate
strategy, and applies the smallest result to the whole image.  The candidates
are the six fast strategies: None, Sub, Up, Average, Paeth, and MinSum
(`5` in oxipng filter numbering).
The sample is capped at 256 KiB, and the sample compression level is capped at
6, 5, or 4 for images above 16 MiB or 64 MiB of filtered data.  A full six-way
trial would be too expensive on large images.

A 593-file sample was drawn from a snapshot of a local PNG/APNG collection
using the 4 GiB raw target in `make-png-corpus.py`; the fixed path list is
`0PNG/png-corpus-4gib.txt`.  The sample totals 4.30 GB of raw pixel data and
includes 27 APNG files and 22 files below 64 KiB raw.  All 593 files encoded
correctly.

Output sizes are deterministic; timings used the best of two runs for `auto`
and `sub` and one run for the other strategies.  The selected strategies were:

| Strategy | Files |
| --- | ---: |
| None | 208 |
| MinSum | 184 |
| Up | 62 |
| Paeth | 87 |
| Sub | 42 |
| Average | 10 |

Compared with always using Sub:

- median output-size improvement: **11.7%**
- mean improvement: 11.5%
- best case: 2.23x smaller
- worst case: 5.9% larger (11 of 593 files were worse than Sub)

The search matched the best of the six fixed/heuristic strategies on 383 of the
593 files.  The remaining differences were usually small; sample-based selection
is not a global optimum, particularly when an image mixes large flat areas with
detailed regions.  The auto path was 1.3 ms slower than `--filter sub` per file
at the median, 2.1 ms at the mean, and 13.1 ms in the worst case.
Images below 64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 593-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 751.333 | — | — | — | 15.5 s | 1.00x |
| bigrams | 752.161 | +0.110% | 303 | 289 | 18.3 s | 1.19x |
| bigent | 764.231 | +1.717% | 335 | 256 | 20.6 s | 1.33x |
| entropy | 768.043 | +2.224% | 320 | 263 | 16.6 s | 1.07x |
| brute | 745.966 | -0.714% | 341 | 247 | 30.7 s | 1.99x |

The "files smaller/larger" counts are over the 593 images; files with identical
sizes are omitted from those two columns.  On this sample `brute` is the only
opt-in strategy smaller than `auto` overall, reducing total output by 0.71% at
1.99x total encoding time.  `bigrams`, `bigent`, and `entropy` are larger than
`auto` overall (+0.11%, +1.72%, and +2.22%) while taking 1.07-1.33x its time.
`auto` remains the default because its sample-based search is much cheaper than
a full encode per candidate.

`--filter` accepts the same strategy numbers as oxipng (`0`-`9`) and accepts a
list such as `--filter 0,1,6-9`.  A list fully encodes every candidate and keeps
the smallest output, so unlike a single greedy `brute` run it is never larger
than any listed strategy; the cost is one full encode per candidate.

`all` expands to `0-13` and includes the four pibp extras.  Two shorter presets
are available: `fast` is `0,13` (`none`, `lz77entropy`) and `good` is
`0,8,9,13` (`none`, `bigent`, `brute`, `lz77entropy`).

On the same 593-file sample (4.30 GB raw), measured in one run with
`-b 128 -p 0 -l 6`:

| Preset | Filters | Total output MB | vs all 14 | Wall time |
| --- | --- | ---: | ---: | ---: |
| `fast` | `0,13` | 744.173 | +0.273% | 30.1 s |
| `good` | `0,8,9,13` | 742.451 | +0.041% | 69.9 s |
| `all` | `0-13` | 742.148 | — | 152.0 s |

`fast` uses only two full encodes; `good` reaches within 0.041% of all fourteen
strategies with four, saving 1.72 MB over `fast` while taking 39.8 s longer.
`brute` is part of `good`
because it is the strongest of the four opt-in strategies on this sample,
though it costs 1.99x `auto` by itself.

## Retained extra selectors

Numbers 10-13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 593-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.384% | +2.454% | 2.77 s | 85.19 s |
| 11 | `conditionalentropy` | +0.444% | +3.026% | 5.44 s | 171.81 s |
| 12 | `lz77` | +0.301% | +1.151% | 5.35 s | 164.38 s |
| 13 | `lz77entropy` | +0.024% | +0.827% | 6.84 s | 197.41 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
593-file sample `brute` is slightly closer (+0.388%) than `lz77entropy`
(+0.827%), which is second.  The other extras are cheaper but lose more size;
none replaces `auto` for the default.

## Allocator

Static musl builds were made with Clang 23.1.7 and an x86_64-linux-musl cross
sysroot, with and without mimalloc.  Nine runs were measured; the table shows
the best wall time and peak RSS from `wait4`.  The decode row decodes a
303-chunk `piBP` file (17.37 MB) at 12 threads without re-encoding; its timing
is the best of the harness's five-decode repetitions and its RSS is from a
single decode.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 138.7 | 132.5 | 1.05x | 72.4 | 93.3 |
| medium auto | 45.5 | 41.6 | 1.09x | 25.2 | 45.4 |
| crop1024 auto | 18.7 | 17.3 | 1.08x | 13.2 | 21.4 |
| small auto (128x128) | 1.3 | 1.2 | 1.08x | 13.2 | 13.2 |
| large sub, `-p 1` | 621.6 | 610.2 | 1.02x | 51.0 | 55.4 |
| decode `piBP`, `-p 12` | 14.60 | 11.41 | 1.28x | 56.5 | 91.2 |

Mimalloc helps most on parallel decoding (1.28x), the medium and 1024x1024
encoding workloads (1.08-1.09x), and large encode workloads (1.02-1.05x).
It adds up to roughly 21 MiB peak RSS on the encoder workloads and 35 MiB on
parallel decode.  On glibc the same comparison gave 0.90-1.06x (large auto
137.3 to 133.0 ms, decode 11.85 to 11.29 ms, crop1024 18.6 to 17.5 ms), so the
built-in allocator is fine there.
`make musl` enables mimalloc by default; `MUSL_MIMALLOC=0` disables it.

## Reproducing

The sweep helper measures chunk size, cutoff, or thread scaling:

```bash
python3 bench/sweep.py --pibp build/pibp --mode b --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
python3 bench/sweep.py --pibp build/pibp --mode threads --reps 5 image.png
```

The filter and allocator measurements used the same binary with
`-p 0 --filter auto` (or `sub`) and `-f`.
