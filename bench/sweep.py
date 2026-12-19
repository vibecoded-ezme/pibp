#!/usr/bin/env python3
"""Measure pibp chunk-size, cutoff, and thread scaling.

Examples:
  python3 bench/sweep.py --pibp build/pibp --mode b image.png
  python3 bench/sweep.py --pibp build/pibp --mode cutoff --reps 5 image.png
  python3 bench/sweep.py --pibp build/pibp --mode threads image.png
"""

import argparse
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def raw_size(path):
    with Path(path).open("rb") as handle:
        data = handle.read(26)
    if len(data) < 26 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"not a PNG: {path}")
    width, height, depth, color = struct.unpack(">IIBB", data[16:26])
    channels = CHANNELS.get(color)
    if channels is None:
        raise ValueError(f"unsupported PNG color type {color}: {path}")
    row_bytes = (width * channels * depth + 7) // 8
    return width, height, row_bytes * height


def measure(binary, source, args, outdir, repeat):
    output = Path(outdir) / "out.png"
    samples = []
    for _ in range(repeat):
        output.unlink(missing_ok=True)
        start = time.monotonic()
        result = subprocess.run(
            [binary] + args + [str(source), str(output)],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        elapsed = time.monotonic() - start
        if result.returncode != 0:
            raise RuntimeError(f"{source}: {result.stderr.strip()}")
        samples.append(elapsed)
    return min(samples), statistics.median(samples), output.stat().st_size


def report(label, args, raw, outdir, binary, source, repeat):
    best, median, output = measure(binary, source, args, outdir, repeat)
    print(f"| {label} | {best * 1000:.2f} | {median * 1000:.2f} | "
          f"{raw / 1e6 / best:.1f} | {output / 1e6:.3f} | {raw / output:.3f} |")
    return best, output


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--pibp", default="build/pibp")
    parser.add_argument("--mode", choices=("b", "cutoff", "threads"), default="b")
    parser.add_argument("--reps", type=int, default=5)
    parser.add_argument("--outdir", default=None)
    parser.add_argument("--level", type=int, default=6)
    parser.add_argument("--threads", default="1,2,4,6,8,10,12")
    parser.add_argument("images", nargs="+")
    args = parser.parse_args()
    binary = str(Path(args.pibp).resolve())
    outdir = args.outdir or tempfile.mkdtemp(prefix="pibp-bench-")
    Path(outdir).mkdir(parents=True, exist_ok=True)

    for image in args.images:
        width, height, raw = raw_size(image)
        print(f"\n## {Path(image).name} ({width}x{height}, {raw / 1e6:.3f} MB raw)\n")
        print("| Configuration | Best ms | Median ms | MB/s | Output MB | Ratio |")
        print("| --- | ---: | ---: | ---: | ---: | ---: |")
        if args.mode == "b":
            for chunk in (32, 64, 128, 256, 512, 1024, 2048, 4096):
                report(f"-b {chunk}", ["-b", str(chunk), "-l", str(args.level),
                                       "-p", "0", "-f"], raw, outdir, binary,
                       image, args.reps)
        elif args.mode == "cutoff":
            report("one-shot", ["--cutoff", "131072", "-l", str(args.level),
                                "-p", "0", "-f"], raw, outdir, binary,
                   image, args.reps)
            report("chunked, 1T", ["-b", "64", "--cutoff", "0", "-l",
                                   str(args.level), "-p", "1", "-f"], raw,
                   outdir, binary, image, args.reps)
            report("chunked, auto", ["-b", "64", "--cutoff", "0", "-l",
                                     str(args.level), "-p", "0", "-f"], raw,
                   outdir, binary, image, args.reps)
        else:
            for threads in args.threads.split(","):
                report(f"-p {threads}", ["-b", "128", "-l", str(args.level),
                                         "-p", threads, "-f"], raw, outdir,
                       binary, image, args.reps)
    return 0


if __name__ == "__main__":
    sys.exit(main())
