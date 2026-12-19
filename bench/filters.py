#!/usr/bin/env python3
"""Compare pibp row-filter selectors by real output size and CPU time.

Usage:
  python3 bench/filters.py --pibp build/pibp image1.png image2.png
  python3 bench/filters.py --json results.json photo.png gradient.png

Each strategy is run `--reps` times; the smallest wall time and CPU time are
reported.  Sizes are deterministic and come from the output PNG file.
"""

import argparse
import json
import pathlib
import resource
import struct
import subprocess
import sys
import tempfile
import time

CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def raw_size(path):
    with open(path, "rb") as handle:
        data = handle.read(26)
    if len(data) < 26 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"not a PNG: {path}")
    width, height, depth, color = struct.unpack(">IIBB", data[16:26])
    channels = CHANNELS.get(color)
    if channels is None:
        raise ValueError(f"unsupported PNG color type {color}: {path}")
    row_bytes = (width * channels * depth + 7) // 8
    return row_bytes * height

STANDARD = ["none", "sub", "up", "average", "paeth"]
EXISTING = STANDARD + ["minsum", "entropy", "bigrams", "bigent", "brute"]
EXPERIMENTAL = ["runlength", "conditionalentropy", "lz77", "lz77entropy"]
ALL = EXISTING + EXPERIMENTAL


def measure(binary, image, strategy, outdir, reps, level, threads, block):
    output = pathlib.Path(outdir) / "out.png"
    best_wall = float("inf")
    best_cpu = float("inf")
    size = None
    for _ in range(reps):
        output.unlink(missing_ok=True)
        before = resource.getrusage(resource.RUSAGE_CHILDREN)
        start = time.monotonic()
        result = subprocess.run(
            [binary, "-f", "-b", str(block), "-p", str(threads),
             "-l", str(level), "--filter", strategy, str(image), str(output)],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        wall = time.monotonic() - start
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
        if result.returncode != 0:
            raise RuntimeError(f"{image} {strategy}: {result.stderr.strip()}")
        cpu = (after.ru_utime - before.ru_utime) + (after.ru_stime - before.ru_stime)
        current = output.stat().st_size
        if size is None:
            size = current
        elif size != current:
            raise RuntimeError(f"{image} {strategy}: non-deterministic size")
        best_wall = min(best_wall, wall)
        best_cpu = min(best_cpu, cpu)
    return {"size": size, "wall_s": best_wall, "cpu_s": best_cpu}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pibp", default="build/pibp")
    parser.add_argument("--reps", type=int, default=2)
    parser.add_argument("--level", type=int, default=6)
    parser.add_argument("--threads", default="0")
    parser.add_argument("--block", type=int, default=128)
    parser.add_argument("--json", default=None)
    parser.add_argument("images", nargs="+")
    args = parser.parse_args()
    binary = str(pathlib.Path(args.pibp).resolve())
    outdir = tempfile.mkdtemp(prefix="pibp-filters-")
    results = {}
    totals = {strategy: 0 for strategy in ALL}
    for image in args.images:
        results[image] = {}
        print(f"\n## {pathlib.Path(image).name}\n")
        print("| Strategy | Bytes | Ratio | Wall s | CPU s |")
        print("| --- | ---: | ---: | ---: | ---: |")
        raw = raw_size(image)
        for strategy in ALL:
            data = measure(binary, image, strategy, outdir, args.reps,
                           args.level, args.threads, args.block)
            results[image][strategy] = data
            totals[strategy] += data["size"]
            print(f"| {strategy} | {data['size']} | {raw / data['size']:.3f} "
                  f"| {data['wall_s']:.3f} | {data['cpu_s']:.3f} |")
    print("\n## Totals\n")
    print("| Strategy | Total bytes | Wall s | CPU s |")
    print("| --- | ---: | ---: | ---: |")
    for strategy in ALL:
        wall = sum(results[i][strategy]["wall_s"] for i in args.images)
        cpu = sum(results[i][strategy]["cpu_s"] for i in args.images)
        print(f"| {strategy} | {totals[strategy]} | {wall:.3f} | {cpu:.3f} |")
    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(results, indent=1) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
