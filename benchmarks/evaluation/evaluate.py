#!/usr/bin/env python3
"""Runs the evaluation experiments and plots them.

Every experiment is a sweep of random_modification runs. One run fills a logical
file, applies random modifications, and reports the container state per window of
operations plus sequential and random read speed before and after. Two files come out
per experiment in the output directory:

  <experiment>.csv         one row per run: parameters, fill speed, ratios, read speed
                           before and after, speed of the first and last window
  <experiment>_series.csv  one row per window of every run (degradation over time)

Usage:
  evaluate.py run  --bin PATH_TO/random_modification --out DIR [--dir DISK_DIR]
                   [--data FILE] [--file-mb 256] [--ops 100000] [--only NAME ...]
  evaluate.py plot --out DIR

Experiments:
  sequential  fill and read speed and ratio per compressor and file size
  cache       cache on and off, fixed strategy, no defragmentation
  strategy    every allocation strategy, cache on, no defragmentation
  defrag      fragmentation threshold (defragmentation policy), one strategy
  blocksize   block size against file size, with modifications of matching size
  compare     the optimal compio scenario (the same run the other libraries get)
"""

import argparse
import csv
import itertools
import os
import re
import subprocess
import sys

COMPRESSORS = ["none", "lz4", "zstd", "zlib"]


def experiments(file_mb, ops):
    base = {"file-mb": file_mb, "ops": ops, "window": max(1, ops // 20)}
    exps = {}

    exps["sequential"] = [
        dict(base, compressor=c, **{"file-mb": size, "ops": 0})
        for c in COMPRESSORS
        for size in sorted({max(16, file_mb // 4), file_mb})
    ]
    exps["cache"] = [
        dict(base, compressor="lz4", strategy="best", threshold=100, **{"cache-blocks": cache})
        for cache in (0, 8192)
    ]
    exps["strategy"] = [
        dict(base, compressor="lz4", strategy=s, threshold=100) for s in ("first", "best", "worst", "next")
    ]
    exps["defrag"] = [
        dict(base, compressor="lz4", strategy="best", threshold=t) for t in (100, 50, 30, 10)
    ]
    blocks = [(4096, "4096"), (16384, "16384"), (65536, "65536")]
    exps["blocksize"] = [
        dict(base, compressor="lz4", strategy="best", threshold=100, block=b,
             **{"file-mb": size, "size-mean": b // 2, "size-sigma": max(1, b // 8)})
        for (b, _), size in itertools.product(blocks, sorted({max(16, file_mb // 4), file_mb}))
    ]
    exps["compare"] = [
        dict(base, compressor=c, strategy="best", threshold=30) for c in ("lz4", "zstd")
    ]
    return exps


def run_once(binary, params, disk_dir, data):
    cmd = [binary, f"--dir={disk_dir}"]
    if data:
        cmd.append(f"--data={data}")
    cmd += [f"--{k}={v}" for k, v in params.items()]
    out = subprocess.run(cmd, check=True, capture_output=True, text=True).stdout
    return parse(out)


def parse(text):
    result = {"series": []}
    header = None
    for line in text.splitlines():
        if line.startswith("# fill:"):
            m = re.search(r"fill: ([\d.]+) MiB/s, container (\d+) bytes, ratio ([\d.]+)", line)
            result["fill_mib_s"], result["fill_container"], result["fill_ratio"] = m.groups()
        elif line.startswith("# before:") or line.startswith("# after:"):
            tag = line[2:line.index(":")]
            m = re.search(r"sequential read ([\d.]+) MiB/s, random 4 KiB read (\d+) ops/s", line)
            result[f"{tag}_seq_mib_s"], result[f"{tag}_rand_ops_s"] = m.groups()
        elif line.startswith("# close:"):
            m = re.search(r"\(ratio ([\d.]+)\), on disk (\d+) bytes \(ratio ([\d.]+)\)", line)
            result["final_ratio"], _, result["final_disk_ratio"] = m.groups()
        elif line.startswith("ops,"):
            header = line.split(",")
        elif header and line and not line.startswith("#"):
            result["series"].append(dict(zip(header, line.split(","))))
    series = result["series"]
    if series:
        result["first_ops_s"] = series[0]["ops_per_s"]
        result["last_ops_s"] = series[-1]["ops_per_s"]
        result["final_fragmentation"] = series[-1]["fragmentation_percent"]
        result["final_free_regions"] = series[-1]["free_regions"]
    return result


def cmd_run(args):
    os.makedirs(args.out, exist_ok=True)
    exps = experiments(args.file_mb, args.ops)
    for name, runs in exps.items():
        if args.only and name not in args.only:
            continue
        rows, series_rows = [], []
        for idx, params in enumerate(runs):
            print(f"[{name}] {idx + 1}/{len(runs)} {params}", file=sys.stderr, flush=True)
            res = run_once(args.bin, params, args.dir, args.data)
            row = {**params, **{k: v for k, v in res.items() if k != "series"}}
            rows.append(row)
            for s in res["series"]:
                series_rows.append({"run": idx, **{k: params.get(k, "") for k in params}, **s})
        write_csv(os.path.join(args.out, f"{name}.csv"), rows)
        write_csv(os.path.join(args.out, f"{name}_series.csv"), series_rows)


def write_csv(path, rows):
    if not rows:
        return
    fields = []
    for row in rows:
        for key in row:
            if key not in fields:
                fields.append(key)
    with open(path, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def read_csv(path):
    with open(path) as f:
        return list(csv.DictReader(f))


def cmd_plot(args):
    import matplotlib

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    # Axis choices per experiment: which parameter tells the runs apart.
    vary = {"cache": "cache-blocks", "strategy": "strategy", "defrag": "threshold"}
    metrics = [
        ("ops_per_s", "operations per second"),
        ("container_ratio", "container size / logical size"),
        ("fragmentation_percent", "fragmentation, %"),
    ]
    for name, key in vary.items():
        path = os.path.join(args.out, f"{name}_series.csv")
        if not os.path.exists(path):
            continue
        rows = read_csv(path)
        fig, axes = plt.subplots(1, len(metrics), figsize=(4.2 * len(metrics), 3.4))
        for ax, (metric, label) in zip(axes, metrics):
            for value in dict.fromkeys(r[key] for r in rows):
                pts = [r for r in rows if r[key] == value]
                ax.plot([float(r["ops"]) for r in pts], [float(r[metric]) for r in pts],
                        label=f"{key}={value}", marker="o", markersize=2.5, linewidth=1)
            ax.set_xlabel("modifications")
            ax.set_ylabel(label)
            ax.grid(alpha=0.3)
        axes[0].legend(fontsize=7)
        fig.tight_layout()
        fig.savefig(os.path.join(args.out, f"{name}.pdf"))
        plt.close(fig)

    summary = os.path.join(args.out, "sequential.csv")
    if os.path.exists(summary):
        rows = read_csv(summary)
        fig, axes = plt.subplots(1, 3, figsize=(12.6, 3.4))
        for ax, (col, label) in zip(axes, [("fill_mib_s", "write, MiB/s"),
                                           ("before_seq_mib_s", "sequential read, MiB/s"),
                                           ("fill_ratio", "container size / logical size")]):
            for size in dict.fromkeys(r["file-mb"] for r in rows):
                pts = [r for r in rows if r["file-mb"] == size]
                ax.bar([i + 0.4 * list(dict.fromkeys(r["file-mb"] for r in rows)).index(size)
                        for i in range(len(pts))],
                       [float(r[col]) for r in pts], width=0.4, label=f"{size} MiB")
            ax.set_xticks([i + 0.2 for i in range(len(COMPRESSORS))])
            ax.set_xticklabels([r["compressor"] for r in rows if r["file-mb"] == rows[0]["file-mb"]])
            ax.set_ylabel(label)
            ax.grid(alpha=0.3, axis="y")
        axes[0].legend(fontsize=7)
        fig.tight_layout()
        fig.savefig(os.path.join(args.out, "sequential.pdf"))
        plt.close(fig)

    summary = os.path.join(args.out, "blocksize.csv")
    if os.path.exists(summary):
        rows = read_csv(summary)
        fig, axes = plt.subplots(1, 3, figsize=(12.6, 3.4))
        for ax, (col, label) in zip(axes, [("first_ops_s", "operations per second (first window)"),
                                           ("after_rand_ops_s", "random 4 KiB read after, ops/s"),
                                           ("final_ratio", "container size / logical size")]):
            for size in dict.fromkeys(r["file-mb"] for r in rows):
                pts = [r for r in rows if r["file-mb"] == size]
                ax.plot([int(r["block"]) for r in pts], [float(r[col]) for r in pts],
                        marker="o", label=f"{size} MiB")
            ax.set_xscale("log", base=2)
            ax.set_xlabel("block size, bytes")
            ax.set_ylabel(label)
            ax.grid(alpha=0.3)
        axes[0].legend(fontsize=7)
        fig.tight_layout()
        fig.savefig(os.path.join(args.out, "blocksize.pdf"))
        plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    run = sub.add_parser("run")
    run.add_argument("--bin", required=True)
    run.add_argument("--out", required=True)
    run.add_argument("--dir", default="/var/tmp", help="directory on the disk under test")
    run.add_argument("--data", help="payload file, e.g. webster or enwik9")
    run.add_argument("--file-mb", type=int, default=256)
    run.add_argument("--ops", type=int, default=100000)
    run.add_argument("--only", nargs="*")
    run.set_defaults(func=cmd_run)
    plot = sub.add_parser("plot")
    plot.add_argument("--out", required=True)
    plot.set_defaults(func=cmd_plot)
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
