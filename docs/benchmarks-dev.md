# Developer benchmarks

These measurements justify `pibp`'s encoder defaults and parameter choices:
chunk size, single-shot cutoff, filter search, and allocator.  They are
primarily useful when changing the encoder.  User-facing throughput, thread
scaling, and comparison with other encoders are in
[`benchmarks.md`](benchmarks.md).

The hardware and measurement setup are the same as in
[`benchmarks.md#setup`](benchmarks.md#setup): an AMD Ryzen 5 5600, tmpfs
storage, pibp 0.8.1, zlib-ng 2.3.3, libdeflate 1.26, five measured runs with
the best wall time, level 6, `--filter auto`, and `-p 0` (12 logical CPUs)
unless stated otherwise.  The test images are the 4130x3024 RGB photograph and
its square crops described in [`benchmarks.md`](benchmarks.md).

## Chunk size

### 4130x3024 RGB, 37.467 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 126.73 | 127.44 | 295.7 | 19.801 | 1.892 |
| -b 64 | 135.12 | 137.09 | 277.3 | 18.216 | 2.057 |
| -b 128 | 138.30 | 142.46 | 270.9 | 17.366 | 2.157 |
| -b 256 | 144.97 | 146.44 | 258.4 | 17.050 | 2.198 |
| -b 512 | 148.21 | 149.71 | 252.8 | 16.850 | 2.224 |
| -b 1024 | 162.87 | 164.75 | 230.0 | 16.752 | 2.237 |
| -b 2048 | 168.22 | 171.30 | 222.7 | 16.731 | 2.239 |
| -b 4096 | 182.70 | 184.49 | 205.1 | 16.706 | 2.243 |

Speed stays within about 17% from 32 KiB to 512 KiB (127 to 148 ms), while
ratio improves with larger chunks.  32 KiB is 8.4% faster than the default
128 KiB but produces 14.0% more output (19.801 vs 17.366 MB).  128 KiB produces
3.1% more output than 512 KiB (17.366 vs 16.850 MB).  512 KiB to 1 MiB are
worth using when ratio matters more than throughput.

### 512x512 RGB, 0.786 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 6.44 | 6.63 | 122.2 | 0.331 | 2.377 |
| -b 64 | 6.51 | 7.13 | 120.8 | 0.321 | 2.453 |
| -b 128 | 7.64 | 7.68 | 103.0 | 0.314 | 2.502 |
| -b 256 | 10.81 | 11.08 | 72.7 | 0.311 | 2.527 |
| -b 512 | 16.94 | 17.18 | 46.4 | 0.310 | 2.533 |
| -b 1024 | 15.16 | 15.31 | 51.9 | 0.295 | 2.669 |
| -b 2048 | 15.25 | 15.52 | 51.6 | 0.295 | 2.669 |
| -b 4096 | 14.82 | 15.53 | 53.1 | 0.295 | 2.669 |

With only 786 KiB of data, a 512 KiB chunk size leaves most workers idle and
runs at 46.4 MB/s.  128 KiB keeps all cores busy at 103.0 MB/s and produces
1.3% more output than 512 KiB (0.314 vs 0.310 MB).  32 KiB is faster at
6.44 ms than 128 KiB at 7.64 ms but produces 5.4% more output.  At 1 MiB and
larger the image fits in one libdeflate stream, which is faster and smaller
than the multi-chunk path.

### 1024x1024 RGB, 3.146 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 16.89 | 17.46 | 186.3 | 1.478 | 2.128 |
| -b 64 | 18.40 | 18.75 | 170.9 | 1.405 | 2.238 |
| -b 128 | 18.28 | 19.68 | 172.1 | 1.361 | 2.312 |
| -b 256 | 20.30 | 21.10 | 154.9 | 1.344 | 2.341 |
| -b 512 | 22.47 | 23.03 | 140.0 | 1.333 | 2.360 |
| -b 1024 | 31.52 | 32.12 | 99.8 | 1.326 | 2.372 |
| -b 2048 | 46.53 | 47.44 | 67.6 | 1.324 | 2.376 |
| -b 4096 | 51.58 | 53.84 | 61.0 | 1.244 | 2.529 |

128 KiB is 18.9% faster than 512 KiB while producing 2.1% more output; 1 MiB
takes 72.4% longer and produces 2.6% less output than 128 KiB.  At 4 MiB the
whole image fits in one libdeflate stream, which is smaller than any
multi-chunk size.

### 2048x2048 RGB, 12.583 MB raw

| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |
| --- | ---: | ---: | ---: | ---: | ---: |
| -b 32 | 51.31 | 53.05 | 245.2 | 6.931 | 1.815 |
| -b 64 | 52.74 | 53.42 | 238.6 | 6.572 | 1.914 |
| -b 128 | 55.38 | 56.75 | 227.2 | 6.411 | 1.963 |
| -b 256 | 56.22 | 57.29 | 223.8 | 6.318 | 1.992 |
| -b 512 | 59.42 | 61.89 | 211.8 | 6.283 | 2.003 |
| -b 1024 | 62.60 | 66.49 | 201.0 | 6.261 | 2.010 |
| -b 2048 | 77.02 | 78.62 | 163.4 | 6.251 | 2.013 |
| -b 4096 | 103.87 | 105.63 | 121.1 | 6.246 | 2.015 |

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
| 128x128 | 0.049 | 2.12 | 2.01 | 2.00 | 1.06x |
| 256x256 | 0.197 | 5.68 | 8.95 | 4.11 | 1.38x |
| 512x512 | 0.786 | 15.12 | 21.71 | 6.65 | 2.27x |
| 1024x1024 | 3.146 | 51.91 | 61.48 | 18.39 | 2.82x |
| 2048x2048 | 12.583 | 185.90 | 206.90 | 55.50 | 3.35x |

At 128x128 the one-shot and chunked paths are within noise.  By 256x256 the
chunked auto path is 1.38x faster, and the advantage grows to 2.3-3.4x for the
larger crops.  The one-shot libdeflate stream also produces 3.5% to 11.5%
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
| default multi-chunk | 13.86 s | 83.36 s | 310.3 | 751.333 | 5.724 | 405.9 |
| forced single stream | 37.61 s | 58.39 s | 114.3 | 745.494 | 5.768 | 418.8 |
| `piBP` decode | 11.38 s | 82.60 s | 377.9 | 751.333 | 5.724 | 408.9 |

The forced single stream is 2.71x slower in wall time than the parallel
default but uses 30.0% less CPU and produces 0.78% smaller output overall.
Per file, single-stream output was smaller on 450 files, identical on 30, and
larger on 113:

| Raw size | Files | Default ms | Single ms | Single/default | Output vs default |
| --- | ---: | ---: | ---: | ---: | ---: |
| <1 MB | 88 | 344 | 466 | 1.35x | -0.621% |
| 1-5 MB | 162 | 3,253 | 5,467 | 1.68x | +1.762% |
| 5-20 MB | 308 | 6,769 | 19,398 | 2.87x | -2.206% |
| 20+ MB | 35 | 3,494 | 12,276 | 3.51x | -0.769% |
| **Total** | **593** | **13,861** | **37,607** | **2.71x** | **-0.777%** |

The `piBP` decode path was 17.9% faster end-to-end than encoding the original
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
| libdeflate | 18.26 s | 118.71 s | 722.6 | 111.1 | 1151.521 | 11.459 | 877.2 |

Parallel frame encoding with per-worker libdeflate compressors reduces the
13.19 GB of frame work to 18.26 s wall time (6.5 cores average) while leaving
the output size unchanged.  Peak RSS is dominated by the largest animation's
decoded frames and the concurrent frame-encoding work buffers.  The 100+ MB
files account for roughly half of the wall time:

| Raw size | Files | Wall s | Output MB |
| --- | ---: | ---: | ---: |
| <1 MB | 6 | 0.02 | 0.585 |
| 1-10 MB | 31 | 0.48 | 24.620 |
| 10-100 MB | 105 | 9.00 | 640.218 |
| 100+ MB | 39 | 8.76 | 486.097 |
| **Total** | **181** | **18.26** | **1151.521** |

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
| 1024x1024 one-shot encode, `-p 1` | 8.75 ms (14.6 MiB) | 20.06 ms (14.2 MiB) | 2.3x |
| 1024x1024 streaming encode, `-p 1` | 6.44 ms (13.3 MiB) | 17.15 ms (13.3 MiB) | 2.7x |
| 1024x1024 streaming encode, `-p 4` | 5.24 ms (13.3 MiB) | 9.56 ms (13.3 MiB) | 1.8x |
| 1024x1024 `--filter sub`, `-p 4` | 4.67 ms | 7.93 ms | 1.7x |
| 1024x1024 interlaced encode, `-p 4` | 47.40 ms (20.9 MiB) | 87.72 ms (19.1 MiB) | 1.9x |
| APNG encode, `-p 4` | 5.36 ms | 13.43 ms | 2.5x |
| Stored PNG streaming decode+encode, `-p 4` | 35.85 ms (14.4 MiB) | 107.93 ms (14.3 MiB) | 3.0x |
| 1024x1024 buffered decode | 0.841 ms | 2.113 ms | 2.5x |
| Stored PNG streaming decode | 1.599 ms | 3.807 ms | 2.4x |
| 1536x1536 `piBP` decode | 3.849 ms | 4.536 ms | 1.2x |
| APNG decode | 0.778 ms | 4.024 ms | 5.2x |

On this machine and these inputs zlib-ng is faster in every measured case,
with the largest gains on APNG decode (5.2x), stored PNG streaming decode plus
encode (3.0x), single-threaded and buffered decode/encode (2.3-2.7x), and
stored PNG streaming decode (2.4x); the parallel `piBP` decode was closer
(1.2x).  This is an observation about the tested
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
detailed regions.  The auto path was 0.8 ms slower than `--filter sub` per file
at the median, 1.4 ms at the mean, and 15.0 ms in the worst case.
Images below 64 KiB of filtered data skip the search and use Sub.

### Opt-in filter strategies

The oxipng-style strategies are available but are not part of `auto`.  A
single run over the 593-file sample produced:

| Strategy | Total output MB | vs auto | Files smaller | Files larger | Time | vs auto |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 751.333 | — | — | — | 14.0 s | 1.00x |
| bigrams | 752.161 | +0.110% | 303 | 289 | 17.5 s | 1.25x |
| bigent | 764.231 | +1.717% | 335 | 256 | 20.6 s | 1.47x |
| entropy | 768.043 | +2.224% | 320 | 263 | 16.2 s | 1.16x |
| brute | 745.966 | -0.714% | 341 | 247 | 30.8 s | 2.20x |

The "files smaller/larger" counts are over the 593 images; files with identical
sizes are omitted from those two columns.  On this sample `brute` is the only
opt-in strategy smaller than `auto` overall, reducing total output by 0.71% at
2.20x total encoding time.  `bigrams`, `bigent`, and `entropy` are larger than
`auto` overall (+0.11%, +1.72%, and +2.22%) while taking 1.16-1.47x its time.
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
| `fast` | `0,13` | 744.173 | +0.273% | 30.2 s |
| `good` | `0,8,9,13` | 742.451 | +0.041% | 69.4 s |
| `all` | `0-13` | 742.148 | — | 151.1 s |

`fast` uses only two full encodes; `good` reaches within 0.041% of all fourteen
strategies with four, saving 1.72 MB over `fast` while taking 39.2 s longer.
`brute` is part of `good`
because it is the strongest of the four opt-in strategies on this sample,
though it costs 2.20x `auto` by itself.

## Retained extra selectors

Numbers 10-13 are the pibp-specific selectors that ship.  Measurements use the
13-image category suite and the 593-file real-world sample described above.
"vs oracle" is the per-image minimum of `lz77`, `lz77entropy`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.

| No. | Strategy | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU |
| ---: | --- | ---: | ---: | ---: | ---: |
| 10 | `runlength` | +0.384% | +2.454% | 2.82 s | 85.66 s |
| 11 | `conditionalentropy` | +0.444% | +3.026% | 5.47 s | 174.28 s |
| 12 | `lz77` | +0.301% | +1.151% | 5.50 s | 175.27 s |
| 13 | `lz77entropy` | +0.024% | +0.827% | 6.86 s | 197.94 s |

`lz77entropy` is the closest to the oracle on the 13-image suite.  On the
593-file sample `brute` is slightly closer (+0.388%) than `lz77entropy`
(+0.827%), which is second.  The other extras are cheaper but lose more size;
none replaces `auto` for the default.

## Allocator

Static musl builds were made with Zig 0.17.1 (bundled clang 22.1.8 and libc++)
for `x86_64-linux-musl`, with and without mimalloc.  Nine runs were measured;
the table shows the best wall time and peak RSS from `wait4`.  The decode row
decodes a 303-chunk `piBP` file (17.37 MB) at 12 threads without re-encoding;
its timing is the best of the harness's five-decode repetitions and its RSS is
from a single decode.

| Workload | musl ms | musl+mimalloc ms | Speedup | musl RSS MiB | mimalloc RSS MiB |
| --- | ---: | ---: | ---: | ---: | ---: |
| large auto | 142.3 | 133.5 | 1.07x | 72.4 | 91.0 |
| medium auto | 45.5 | 43.1 | 1.06x | 25.0 | 45.1 |
| crop1024 auto | 19.0 | 17.5 | 1.09x | 13.4 | 21.0 |
| small auto (128x128) | 1.5 | 1.4 | 1.07x | 13.4 | 13.4 |
| large sub, `-p 1` | 624.0 | 615.9 | 1.01x | 50.8 | 55.0 |
| decode `piBP`, `-p 12` | 14.21 | 11.40 | 1.25x | 54.8 | 89.1 |

Mimalloc helps most on parallel decoding (1.25x), the medium and 1024x1024
encoding workloads (1.06-1.09x), and large encode workloads (1.01-1.07x).
It adds up to roughly 20 MiB peak RSS on the encoder workloads and 34 MiB on
parallel decode.  On glibc the same comparison gave 0.91-1.05x (large auto
140.3 to 133.5 ms, crop1024 18.6 to 18.6 ms, decode 12.1 to 13.3 ms), so the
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
