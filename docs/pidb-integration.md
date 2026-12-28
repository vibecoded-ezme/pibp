# pidb integration

pibp preserves its existing behavior and uses `pidb.h` for the parallel `piBP`
decode path.

## Changes

- `include/pidb.h` is the vendored single-header pidb library (copied from
  `pidb/pidb.h`).
- `src/pidb_impl.cpp` provides the single `PIDB_IMPLEMENTATION` translation
  unit.
- `CMakeLists.txt` adds `src/pidb_impl.cpp` to the `pibp` library targets
  (`pibp_static` and `pibp_shared`), which the `pibp` executable links.
- `src/png_read.cpp`:
  - `decode_chunked()` translates the validated `piBP` entry table into
    `pidb_block` descriptors:
    - input offsets/sizes point into the concatenated IDAT payload;
    - output offsets/sizes are the raw raster row ranges for each independent
      group;
    - non-final groups set `PIDB_BLOCK_SYNC_FLUSH`, replacing `inflate_group`'s
      per-group `completed` buffer copy with pidb's reusable per-worker
      scratch append;
    - output regions are disjoint and tile the unfiltered raster, so pidb's
      built-in boundary/overlap validation covers the block layout as well.
  - Each pidb worker state owns a `RawDecompressor` and one group-sized
    filtered scratch buffer (same memory budget accounting as before).
  - The inflate callback inflates the group's filtered bytes into the worker
    scratch, checks the first-row filter (`None`/`Sub`) for non-first groups,
    computes the per-group Adler-32, and unfilters directly into the pidb
    output region. It reports the raw output size to pidb.
  - The old `std::thread` pool, atomics, error mutex, per-worker completed
    vector, and manual group loop are removed; `pidb_run` provides validation,
    scheduling, inline single-worker execution, worker state management, and
    error propagation.
  - All PNG/APNG parsing, strict `piBP` validation, unfiltering, first-row
    filter rules, Adler-32 combination/verification, and encoding remain in
    `pibp` as before.
- Worker count and the `MAX_PARALLEL_DECODE_BYTES` buffer cap are unchanged,
  so memory boundedness and thread semantics of the original decoder are kept.

## Verification

- `tests/integration.py` passes.
- Transcoding a piBP-tagged PNG with the previous and current binaries produced
  byte-identical output (`cmp`).

## Decode benchmark

Harness: a synthetic 2048x2048 RGBA PNG (`16,777,216` raw bytes) encoded by
the baseline pibp with `-b 128 --cutoff 0 -l 6 --filter 0`, producing 137
`piBP` groups. The harness calls `pibp::read_png()` repeatedly and reports the
best decode time over 15 repetitions; each binary was run three times and the
best time is shown. Peak RSS was collected with `wait4()` and is dominated by
the raw raster and compressed input.

Environment: Linux x86-64, 12 logical CPUs, GCC 16.2.1, release builds, same
bundled zlib-ng/libdeflate sources as the project.  The baseline decoder was
removed after the integration, so this comparison is retained as a historical
measurement.

| Threads | Baseline ms | Current ms | Change | Baseline RSS | Current RSS |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 47.98 | 47.90 | -0.2% | 50.2 MiB | 50.1 MiB |
| 2 | 30.78 | 29.16 | -5.3% | 48.8 MiB | 47.8 MiB |
| 4 | 20.64 | 20.86 | +1.1% | 51.2 MiB | 50.4 MiB |
| 8 | 17.36 | 16.04 | -7.6% | 50.4 MiB | 49.0 MiB |
| 12 | 16.84 | 9.87 | -41% | 55.2 MiB | 53.7 MiB |

No regression was observed outside measurement noise; the current decoder is
faster at 2/8/12 threads, with the largest gain at high thread counts from
pidb's dynamic block scheduling and contiguous group placement.
