# Experimental filter selectors

`pibp` ships four opt-in per-row selectors in addition to the ten standard
strategies: `runlength` (10), `conditionalentropy` (11), `lz77` (12), and
`lz77entropy` (13).  They evaluate the five standard PNG filters (`None`,
`Sub`, `Up`, `Average`, `Paeth`) and pick one for each row by a different
statistic.  They are selection heuristics, not new PNG filters: the output
contains only filter bytes 0–4 and decodes in any standard PNG decoder.
`auto` still samples only standard strategies.  The `fast` preset is `0,13` and
`good` is `0,8,9,13`; `lz77entropy` is the only extra in either.  `all` expands
to `0-13` and includes all four.

The remaining selectors documented below were implemented and benchmarked but
did not make the cut.  They are no longer available in the CLI; their
definitions and measurements are kept for reference.  The measurements in this
document are historical (pibp 0.3.0); newer measurements for the four shipped
selectors are in [`benchmarks-dev.md`](benchmarks-dev.md).

## Names

```text
10 runlength            11 conditionalentropy
12 lz77                 13 lz77entropy
```

They can be used by name or number, alone or in a candidate list:

```bash
pibp --filter runlength input.png output.png
pibp --filter 10 input.png output.png
pibp --filter 0,1,6,7,8,10,11,12,13 input.png output.png
```

Numeric filters 0–9 keep oxipng's numbering.  The pibp extras are 10–13.
Rejected names (`zerocount`, `meansquare`, `tripleentropy`, `minmax`,
`uniquebytes`, `pairfrequency`, `medianabs`, `entropyrate`) are not accepted.

## Common rules

- Residual bytes are interpreted as signed `int8` for all statistics.
- Every candidate filter is applied to the whole scanline before scoring.
- The lowest filter index wins ties, so results are deterministic.
- For the default image's independent chunks, the first row of every chunk uses
  only `None` or `Sub`, because chunks are decoded independently and the first
  row has no previous row in that stream.  Interior rows evaluate all five
  filters; APNG frames and Adam7 pass rows also evaluate all five filters, with
  a missing previous row treated as zero.
- Statistics are computed with integer arithmetic.  Entropy-like scores use
  the same `ilog2i(c)` approximation as the existing `entropy` and `bigent`
  strategies:
  `ilog2i(c) = c*floor(log2(c)) + 2*(c - 2^floor(log2(c)))`, an approximation
  of `c*log2(c)`.  Comparing sums of these terms approximates comparing
  Shannon entropies without floating-point non-determinism.

## Strategies

| Number | Name | Score | Direction | Cost | Status |
| --- | --- | --- | --- | --- | --- |
| — | `zerocount` | number of zero residuals | maximum | O(5n) | rejected |
| — | `meansquare` | sum of `int8(residual)^2` | minimum | O(5n) | rejected |
| 10 | `runlength` | `1 + count(r[i] != r[i-1])`; 0 for an empty row | minimum | O(5n) | shipped |
| 11 | `conditionalentropy` | `H(Y\|X)`, estimated as `S(pairs) - S(bytes)` | maximum | O(5n) | shipped |
| — | `tripleentropy` | `H(X,Y,Z)`, estimated as `S(triples)` | maximum | O(5n log n) | rejected |
| — | `minmax` | maximum absolute signed residual | minimum | O(5n) | rejected |
| — | `uniquebytes` | number of distinct residual values | minimum | O(5n) | rejected |
| — | `pairfrequency` | frequency of the most common bigram | maximum | O(5n) | rejected |
| — | `medianabs` | median absolute signed residual (doubled) | minimum | O(5n + 645) | rejected |
| — | `entropyrate` | blended order-1 and order-2 conditional entropy | maximum | O(5n log n) | rejected |
| 12 | `lz77` | bytes covered by approximate LZ77 matches | maximum | O(5n) | shipped |
| 13 | `lz77entropy` | entropy cost of literal/length and distance symbols | minimum | O(5n) | shipped |

`S(histogram) = sum ilog2i(count)` over non-empty bins.  For `conditionalentropy`,
`S(pairs)` counts every adjacent bigram in the filtered row and `S(bytes)`
counts each pair's left byte (the `X` marginal), matching `H(Y|X)`.  For
`medianabs`, an
odd row is scored as twice the middle value; an even row is scored as the sum
of the two middle values, so the comparison is exact without fractions.

### Triple entropy and entropy rate

`tripleentropy` builds 24-bit keys from each consecutive triple, sorts them,
and sums `ilog2i(run length)` over equal keys.  This avoids a 16,777,216-entry
histogram.  It needs `4*(n-2)` bytes of scratch per worker, reused across the
five candidate filters and across rows.  `n` is bounded by the maximum row
size (8,000,000 bytes for the supported dimensions), so the scratch is bounded
by 32 MiB per worker.

`entropyrate` blends two Markov orders:

```text
score = [S(bigrams) - S(bytes)] + [S(triples) - S(context bigrams)]
```

The first term estimates `H(Y|X)` (order 1); the second estimates
`H(Y|X[t-2],X[t-1])` (order 2).  Blending avoids the degenerate result where
nearly all triples are singletons and every filter receives the same order-2
score.  The cost is one sort per candidate plus linear passes, O(5n log n).

### LZ77 match potential

`lz77` hashes each 3-byte sequence into a 65,536-entry table of last positions,
extends matches up to DEFLATE's 258-byte maximum within its 32 KiB window, and
scores the number of bytes covered by matches.  It is a single linear pass per
candidate, O(5n), with a 512 KiB generation-stamped hash head per worker
(65,536 `uint64` generation/position entries).  It estimates match coverage
only; it does not model Huffman coding or block overhead.

`lz77entropy` keeps the same greedy matcher but scores the estimated coding
cost instead of coverage: it accumulates the literal/length and distance
symbol histograms, adds the length/distance extra bits, and estimates the
symbol entropy with the same `ilog2i` proxy.  It shares the same
generation-stamped hash head (no per-row clearing) and one candidate per hash.
The result is `S(literal/length) + S(distance) + extra bits`, minimized.

## Benchmark

Only `runlength`, `conditionalentropy`, `lz77`, and `lz77entropy` ship.  The
tables below keep the rejected selectors for reference; rows for names that are
not in the CLI are historical measurements.

Setup: AMD Ryzen 5 5600 (6C/12T), 31 GiB, Arch Linux, GCC 16.2.1, zlib-ng
2.3.3, pibp 0.3.0 (historical), tmpfs.  Command: `-b 128 -p 0 -l 6`, best of
two runs.
Size is the actual output PNG size; "best existing" is, per image, the
smallest output of the ten existing strategies (`none` through `brute`).
CPU is user+sys time of the child process.

Images (13, 125.28 MB raw):

- Photographs: three 12–16 MB game screenshots from the user's collection.
- Screenshots: three desktop screenshots, 0.99–3.21 MB files.
- Gradients: two 1024×1024 synthetic RGB/RGBA gradients.
- Pixel art: one 512×512 RGB scene and its 16-color palette version.
- Synthetic: checkerboard, seeded noise, and color stripes.

### Totals

| Strategy | Total MB | vs best existing | Avg wall s | Avg CPU s |
| --- | ---: | ---: | ---: | ---: |
| none | 85.561 | +52.387% | 0.061 | 0.246 |
| sub | 66.806 | +18.983% | 0.062 | 0.259 |
| up | 56.882 | +1.309% | 0.061 | 0.249 |
| average | 62.761 | +11.778% | 0.063 | 0.265 |
| paeth | 58.745 | +4.627% | 0.064 | 0.284 |
| minsum | 58.721 | +4.585% | 0.072 | 0.376 |
| entropy | 58.720 | +4.583% | 0.071 | 0.359 |
| bigrams | 56.724 | +1.027% | 0.077 | 0.406 |
| bigent | 56.773 | +1.114% | 0.094 | 0.566 |
| brute | 56.518 | +0.659% | 0.139 | 1.048 |
| zerocount | 58.938 | +4.970% | 0.068 | 0.316 |
| meansquare | 58.766 | +4.664% | 0.073 | 0.377 |
| runlength | 56.392 | +0.435% | 0.065 | 0.289 |
| conditionalentropy | 56.373 | +0.402% | 0.095 | 0.590 |
| tripleentropy | 56.511 | +0.648% | 0.251 | 2.109 |
| minmax | 61.833 | +10.126% | 0.067 | 0.321 |
| uniquebytes | 59.820 | +6.542% | 0.072 | 0.352 |
| pairfrequency | 58.246 | +3.738% | 0.089 | 0.521 |
| medianabs | 59.129 | +5.310% | 0.074 | 0.383 |
| entropyrate | 57.886 | +3.096% | 0.308 | 2.672 |
| lz77 | 56.267 | +0.213% | 0.086 | 0.505 |
| lz77entropy | 56.127 | -0.036% | 0.106 | 0.664 |

The per-image oracle is 56.147 MB.  `conditionalentropy` is the best new
selector at 56.373 MB (+0.402% over the oracle) and is smaller than `brute`
overall (56.518 MB), while using about 56% of Brute's CPU time.

### Per-image delta from the best existing strategy

Negative values are better; zero means it matched the best existing output.
Values are percentages.

| Strategy | gradient-rgb | gradient-rgba | photo-franklin | photo-jimmy | photo-michael | pixelart-palette | pixelart-rgb | screenshot-1 | screenshot-2 | screenshot-3 | checker | noise | stripes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| zerocount | +0.05 | +69.05 | +4.98 | +3.94 | +7.01 | +4.07 | +2.84 | +1.48 | +2.38 | +2.21 | +5.12 | +0.00 | +11.10 |
| meansquare | +0.05 | +44.14 | +4.06 | +3.91 | +6.82 | +5.14 | +2.76 | +1.33 | +2.46 | +2.03 | +5.12 | +0.00 | +11.10 |
| runlength | +0.05 | +162.71 | +0.09 | +0.50 | +0.02 | +3.01 | +2.84 | +0.90 | +1.72 | +1.51 | +0.00 | +0.00 | +11.10 |
| conditionalentropy | +0.05 | +21.27 | +0.16 | +0.09 | +0.06 | +3.48 | +7.22 | +0.07 | +6.69 | +1.09 | +0.00 | +0.00 | +11.10 |
| tripleentropy | +0.05 | +27.21 | +0.02 | +1.67 | +0.08 | +4.25 | +2.84 | +0.33 | +1.29 | +0.74 | +5.12 | +0.00 | +11.10 |
| minmax | +2.39 | +6.81 | +7.18 | +7.27 | +16.82 | +44.98 | +18.16 | +2.73 | +7.49 | +7.64 | +0.00 | +0.00 | +0.00 |
| uniquebytes | +2.39 | +3.06 | +6.68 | +4.83 | +9.78 | +5.19 | +2.87 | +1.29 | +3.25 | +1.95 | +0.00 | +0.00 | +0.00 |
| pairfrequency | +0.05 | +20.52 | +1.75 | +3.71 | +5.80 | +3.72 | +2.84 | +1.38 | +2.94 | +2.24 | +5.12 | +0.00 | +11.10 |
| medianabs | +35.59 | +76.92 | +3.97 | +4.71 | +7.42 | +22.31 | +79.74 | +4.06 | +1.42 | +3.82 | +167.89 | +0.00 | +236.70 |
| entropyrate | +0.05 | +21.27 | +6.47 | +0.91 | +2.29 | +3.48 | +7.28 | +0.81 | +11.93 | +0.78 | +0.00 | +0.00 | +11.10 |
| lz77 | +0.23 | +3.25 | +0.00 | +0.44 | +0.02 | +5.25 | +1.74 | +0.06 | +1.28 | +0.58 | +0.00 | +0.00 | +0.00 |
| lz77entropy | +0.00 | +1.98 | -0.13 | -0.02 | -0.07 | +0.57 | +0.05 | +0.01 | +0.55 | -0.33 | +6.24 | +0.00 | +11.10 |

### Category totals

Percent above the per-image best existing strategy, summed per category.

| Strategy | photos | screenshots | gradients | pixel art | synthetic |
| --- | ---: | ---: | ---: | ---: | ---: |
| zerocount | +5.396 | +1.926 | +39.305 | +3.232 | +0.138 |
| meansquare | +5.073 | +1.855 | +25.135 | +3.514 | +0.138 |
| runlength | +0.207 | +1.296 | +92.593 | +2.894 | +0.121 |
| conditionalentropy | +0.097 | +2.671 | +12.120 | +6.032 | +0.121 |
| tripleentropy | +0.624 | +0.748 | +15.499 | +3.288 | +0.138 |
| minmax | +10.928 | +5.230 | +4.903 | +26.700 | +0.000 |
| uniquebytes | +7.225 | +2.117 | +2.768 | +3.608 | +0.000 |
| pairfrequency | +3.999 | +2.088 | +11.695 | +3.119 | +0.138 |
| medianabs | +5.560 | +3.050 | +59.104 | +61.462 | +3.138 |
| entropyrate | +2.897 | +4.915 | +12.120 | +6.069 | +0.121 |
| lz77 | +0.165 | +0.589 | +1.948 | +2.856 | +0.000 |
| lz77entropy | -0.067 | +0.157 | +1.126 | +0.221 | +0.142 |

### Per-image winners

| Image | Best existing | Best new | New vs existing |
| --- | ---: | ---: | ---: |
| gradient-rgb.png | paeth 27,987 | zerocount 28,001 | +0.050% |
| gradient-rgba.png | brute 36,938 | uniquebytes 38,067 | +3.056% |
| photo-franklin.png | bigent 12,844,702 | tripleentropy 12,847,817 | +0.024% |
| photo-jimmy.png | brute 17,228,727 | conditionalentropy 17,244,920 | +0.094% |
| photo-michael.png | brute 18,886,333 | runlength 18,889,704 | +0.018% |
| pixelart-palette.png | paeth 1,694 | runlength 1,745 | +3.011% |
| pixelart-rgb.png | paeth 3,628 | meansquare 3,728 | +2.756% |
| screenshot-1.png | brute 3,030,325 | conditionalentropy 3,032,508 | +0.072% |
| screenshot-2.png | brute 2,334,931 | tripleentropy 2,365,137 | +1.294% |
| screenshot-3.png | brute 953,226 | tripleentropy 960,250 | +0.737% |
| synthetic-checker.png | bigrams 2,675 | runlength 2,675 | +0.000% |
| synthetic-noise.png | none 787,469 | zerocount 787,469 | +0.000% |
| synthetic-stripes.png | bigrams 8,694 | minmax 8,694 | +0.000% |

## Conclusions

- Most experimental selectors do not beat the per-image best existing strategy.
  `lz77entropy` is the exception: in these 0.3.0 measurements it is 0.037%
  below the per-image oracle on the 13-image suite and 0.237% above it on the
  298-file sample, where it is better than `brute` at lower CPU.  On the
  current 0.8.0 593-file sample, `brute` is slightly closer to the oracle
  (+0.388%) than `lz77entropy` (+0.827%), while `lz77entropy` remains closest
  on the 13-image suite (+0.024%); see developer benchmarks.
- A second round of `lz77entropy` refinements (joint length/distance entropy,
  fixed and approximate dynamic Huffman costs, block entropy, match-length
  thresholds, cost-based acceptance, and a combined score) did not improve
  aggregate size; all were removed.
- Within the first batch, `conditionalentropy` is the best selector.  It is
  smaller than `brute` in aggregate, uses less CPU than Brute, and is close to
  the per-image oracle.  It is still not consistently better than
  `bigent`/`brute` on screenshots and loses on pixel art.
- `runlength` is cheap and performs well on photographs and screenshots, but
  misses the long-range structure that `bigent` and `brute` exploit.
- `tripleentropy` is competitive on photographs and screenshots but costs
  roughly 2× the CPU of `brute` and 3.5× that of `conditionalentropy`.
- `zerocount`, `meansquare`, `minmax`, `uniquebytes`, and `medianabs` are not
  competitive; simple residual statistics correlate weakly with DEFLATE size.
- `entropyrate` remains the weakest; the blended estimator avoids the earlier
  collapse to `None`, but is still about 3% above the oracle and the most
  CPU-expensive strategy.
- These results confirm the warning in the task: lower statistical scores do
  not reliably produce smaller DEFLATE streams, and gains are strongly
  image-type dependent.

At that point `auto` was unchanged and every experimental selector remained
opt-in.

## Second experimental batch

Nine further families were implemented and benchmarked on the same image set
and on a deterministic 298-file sample of the user's home PNG collection
(219.3 MB oracle output).  Only `lz77` was retained:

| Family | Suite vs oracle | Sample vs oracle | Decision |
| --- | ---: | ---: | --- |
| BlockEntropy 16 / 32 / 64 / 128 | +0.152 / +0.181 / +0.835 / +1.295% | +1.779 / +1.609% (16/32) | removed |
| HuffmanCost | +4.598% | — | removed |
| ConditionalEntropy2 | +46.747% | — | removed |
| ConditionalEntropy3 | +51.500% | — | removed |
| Autocorrelation | +38.288% | — | removed |
| ZeroDensity 16 / 32 / 64 | +10.485 / +9.673 / +9.814% | — | removed |
| ZeroRun / weighted | +8.270 / +4.311% | — | removed |
| ZeroOrderFirstOrderHybrid | +19.712% | — | removed |
| LZ77MatchPotential | +0.213% | +1.345% | retained |

LZ77 is the most stable of the batch: worst per-image regression +5.25% on the
suite and +50.8% on the sample, with 11.8 s CPU over the 298-file sample.
HuffmanCost and BlockEntropy were the closest of the removed families, but
BlockEntropy's worst case exceeded +40% on small icons and its CPU cost was
2.3× LZ77's; HuffmanCost was still +4.6% above the oracle.

ConditionalEntropy2/3 are the clearest failures: scanline-sized samples have
almost one distinct context per position, so the thresholded estimate often
ties across all five filters and collapses to `None`.  Autocorrelation and
ZeroDensity are also poorly correlated with actual DEFLATE size.

## LZ77MatchPotential improvements

The baseline `lz77` matcher was compared with six families of changes on both
datasets.  Sizes are relative to the per-image minimum of `lz77`, `bigrams`,
`brute`, `runlength`, and `conditionalentropy`; CPU is total child user+sys
time.  Variant CPU was measured before the final matcher optimization.

| Variant | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU | Retained |
| --- | ---: | ---: | ---: | ---: | --- |
| `lz77` baseline | +0.212% | +1.205% | 6.6 s | 63.3 s | baseline |
| `lz77cost` | +0.339% | +0.840% | 12.0 s | 97.4 s | no |
| `lz77greedy` (4 candidates) | +0.261% | +1.186% | 18.1 s | 143.5 s | no |
| `lz77lazy` | +0.558% | +1.039% | 14.9 s | 122.6 s | no |
| `lz77cand2` | +0.273% | +1.185% | 14.4 s | 116.4 s | no |
| `lz77cand8` | +0.259% | +1.183% | 23.2 s | 186.2 s | no |
| `lz77cand16` | +0.257% | +1.190% | 29.7 s | 252.9 s | no |
| `lz77literal` | +0.058% | +0.601% | 19.6 s | 158.6 s | no |
| `lz77huffman` | -0.041% | +0.151% | 19.4 s | 157.3 s | no |
| `lz77entropy` | -0.037% | +0.237% | 8.6 s | 74.7 s | **yes** |

`lz77entropy` reuses the baseline's greedy match selection and scores the
result with symbol entropy plus extra bits.  It is the best balance:

- On the 13-image suite it is 0.037% below the per-image oracle and 37% cheaper
  than `brute`.
- On the 298-file sample it is 0.237% above the oracle, 0.117 points better
  than `brute`, at 13% less CPU.
- It is 2.1× cheaper than `lz77huffman` on the sample for 0.086 points of size.

Multi-candidate chains, lazy matching, and literal-only Huffman costs did not
pay for their CPU.  The dynamic-Huffman model was competitive but too
expensive.  The baseline `lz77` is preserved unchanged.

## LZ77Entropy improvements

A second round of experiments modified the `lz77entropy` matcher and cost
model.  The oracle here is the per-image minimum of `lz77`, `lz77entropy`,
`bigrams`, `brute`, `runlength`, and `conditionalentropy`; CPU is total child
user+sys time.  Every variant was rejected.

| Variant | Suite vs oracle | Sample vs oracle | Suite CPU | Sample CPU | Retained |
| --- | ---: | ---: | ---: | ---: | --- |
| `lz77entropy` baseline | +0.027% | +0.336% | 8.8 s | 76.9 s | baseline |
| `lz77joint` | +0.031% | +0.382% | 12.4 s | 105.1 s | no |
| `lz77pair` | +0.033% | +0.403% | 12.4 s | 102.9 s | no |
| `lz77fixed` | +0.429% | — | 12.2 s | — | no |
| `lz77block16` | +0.196% | — | 30.2 s | — | no |
| `lz77block32` | +0.145% | — | 22.3 s | — | no |
| `lz77block64` | +0.106% | — | 18.3 s | — | no |
| `lz77block128` | +0.098% | +0.969% | 16.0 s | 133.4 s | no |
| `lz77block256` | +0.095% | +0.746% | 14.4 s | 119.1 s | no |
| `lz77dynamic` | +0.065% | +0.361% | 12.4 s | 103.7 s | no |
| `lz77min4` | +1.922% | — | 11.4 s | — | no |
| `lz77accept` | +0.027% | +0.336% | 13.6 s | 109.2 s | no |
| `lz77combo` | +0.046% | +0.466% | 12.1 s | 101.2 s | no |

Observations:

- No variant improved on the baseline's aggregate size.
- `lz77dynamic` came closest (+0.361% versus +0.336% on the sample) but used
  35% more CPU.
- `lz77accept` produced byte-identical selection on the sample while using 42%
  more CPU; the cost check rarely rejected a match.
- Joint length/distance entropy was slightly worse than the combined
  literal/length alphabet, and independent `H(L)+H(D)` was worse again.
- Block-aware entropy degraded as block size shrank; 128/256-byte blocks were
  the least bad, at roughly 70% more CPU.
- `lz77min4` lost substantially on photographs because short matches are often
  still profitable.
- The baseline had 53 sample wins and 200 losses against the six-strategy
  oracle; no variant exceeded 54 wins.

The variants add only small histograms (length/distance pairs or block
counters) on top of the same hash head, so memory was not the limiting factor.
The existing `lz77entropy` remains unchanged; its accuracy is already close to
the cost of the alternatives, and every attempted refinement traded more CPU
for equal or worse DEFLATE size.

## Reproducing

`bench/filters.py` runs every strategy over the given images and reports
actual output size, wall time, and child CPU time:

```bash
python3 bench/filters.py --pibp build/pibp --reps 2 photo.png screenshot.png
python3 bench/filters.py --pibp build/pibp --json results.json *.png
```
