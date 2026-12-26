#!/usr/bin/env python3
"""Runs the evaluation experiments and plots them.

Every experiment is a sweep of random_modification runs. One run fills a logical
file, applies random modifications, and reports the container state per window of
operations plus sequential and random read speed before and after. Two files come out
per experiment in the output directory:

  <experiment>.csv         one row per configuration: parameters, fill speed, ratios, read speed
                           before and after, speed of the first and last window; the median
                           over --reps repetitions with different seeds
  <experiment>_runs.csv    the same, one row per repetition
  <experiment>_series.csv  one row per window of every configuration (median over repetitions)

Usage:
  evaluate.py run  --bin PATH_TO/random_modification --out DIR [--dir DISK_DIR]
                   [--data FILE] [--file-mb 256] [--ops 100000] [--reps 3] [--only NAME ...]
  evaluate.py plot --out DIR

Experiments:
  sequential  fill and read speed and ratio per compressor and file size
  cold        the same with the page cache dropped before every read measurement
  cache       cache on and off, fixed strategy, no defragmentation
  strategy    every allocation strategy, cache on, no defragmentation
  defrag      fragmentation threshold (defragmentation policy), one strategy
  blocksize   block size against file size, with modifications of matching size
  sparse      defragmentation with and without hole punching: container size against disk usage
  compare     compio against stdio, Seekable Zstd and zran (needs --compare-bin)
  hotregion   the same libraries under reads that concentrate in a moving hot region
  memory      memory of the same libraries against the file size, compio with several cache sizes
"""

import argparse
import csv
import itertools
import os
import re
import statistics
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
    # The working set (about 60% of a 64 MiB file after compression) fits into the larger
    # caches, so the sweep shows where the cache starts to matter.
    exps["cold"] = [dict(run, cold=1) for run in exps["sequential"]]
    exps["cache"] = [
        dict(base, compressor="lz4", strategy="best", threshold=100, **{"file-mb": min(file_mb, 64), "cache-blocks": cache})
        for cache in (0, 256, 1024, 4096, 16384)
    ]
    exps["strategy"] = [
        dict(base, compressor="lz4", strategy=s, threshold=100) for s in ("first", "best", "worst", "next")
    ]
    # Compaction runs at a publication that finds enough space unused over a whole interval,
    # so the workload mixes inserts and erases and publishes twice per interval, as an
    # application does when it goes idle.
    exps["defrag"] = [
        dict(base, compressor="lz4", strategy="best", threshold=t, overwrite=50, insert=25, erase=25,
             **{"flush-every": max(1, ops // 100)})
        for t in (100, 15, 10, 7, 5)
    ]
    exps["sparse"] = [
        dict(base, compressor="lz4", strategy="best", threshold=t, overwrite=50, insert=25, erase=25,
             **{"flush-every": max(1, ops // 100), "punch-holes": holes})
        for t in (100, 10)
        for holes in (0, 1)
    ]
    blocks = [(4096, "4096"), (16384, "16384"), (65536, "65536")]
    exps["blocksize"] = [
        dict(base, compressor="lz4", strategy="best", threshold=100, block=b,
             **{"file-mb": size, "size-mean": b // 2, "size-sigma": max(1, b // 8)})
        for (b, _), size in itertools.product(blocks, sorted({max(16, file_mb // 4), file_mb}))
    ]
    return exps


def compare_runs(file_mb):
    """Runs of compare_libs: compio against stdio, Seekable Zstd and zran, same payload."""
    runs = [{"lib": "stdio"}]
    runs += [{"lib": "compio", "compressor": c} for c in ("lz4", "zstd", "zlib")]
    runs += [{"lib": "zstd-seekable"}, {"lib": "zran"}]
    return [dict(r, **{"file-mb": file_mb, "cold": cold}) for cold in (0, 1) for r in runs]


def hot_runs(file_mb):
    """Reads in a hot region of 128 KiB that moves every `switch` reads (switch 1 is uniform)."""
    runs = [{"lib": "stdio"}, {"lib": "zran"}]
    runs += [{"lib": "compio", "compressor": "zstd", "block": b} for b in (4096, 16384, 65536)]
    runs += [{"lib": "zstd-seekable", "block": b} for b in (4096, 16384, 65536)]
    return [dict(r, **{"file-mb": file_mb, "cold": cold, "pattern": "hot", "switch": sw})
            for sw in (1, 64, 4096) for cold in (0, 1) for r in runs]


def memory_runs(file_mb):
    """Equal granularity of 32 KiB. The memory of compio is mostly its cache: 4096 blocks of this size
    take as much as the default configuration, 128 MiB."""
    runs = [{"lib": "stdio"}, {"lib": "zstd-seekable", "level": 5}, {"lib": "zran"}]
    runs += [{"lib": "compio", "compressor": "zstd", "cache-blocks": blocks, "threads": threads}
             for threads in (1, 8) for blocks in (16, 64, 256, 1024, 4096)]
    return [dict(r, **{"file-mb": size, "block": 32768, "reads": 2000}) for size in (file_mb // 16, file_mb // 4, file_mb) for r in runs]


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
        elif line.startswith("# metadata after fill:"):
            m = re.search(r"fill: (\d+) bytes, ([\d.]+)%", line)
            result["metadata_fill_bytes"], result["metadata_fill_percent"] = m.groups()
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


def run_compare(args, name, runs):
    if not (args.compare_bin and args.data):
        print(f"[{name}] skipped: needs --compare-bin and --data", file=sys.stderr)
        return
    header = ("lib,compressor,file_mb,block,container_bytes,index_bytes,ratio,build_mib_s,seq_read_mib_s,"
              "rand_read_ops_s,overwrite_ops_s,seq_read_after_mib_s,rand_read_after_ops_s,cold,pattern,switch,"
              "cache_blocks,build_memory_mib,read_memory_mib,overwrite_memory_mib").split(",")
    rows = []
    for idx, params in enumerate(runs):
        reps = []
        for rep in range(args.reps):
            print(f"[{name}] {idx + 1}/{len(runs)} rep {rep + 1}/{args.reps} {params}", file=sys.stderr, flush=True)
            cmd = [args.compare_bin, f"--data={args.data}", f"--dir={args.dir}"]
            cmd += [f"--{k}={v}" for k, v in params.items()]
            out = subprocess.run(cmd, capture_output=True, text=True)
            if out.returncode != 0:
                print(f"  failed: {out.stderr.strip()}", file=sys.stderr)
                break
            reps.append({**dict(zip(header, out.stdout.strip().split(","))), "threads": params.get("threads", 0)})
        if reps:
            rows.append(aggregate(reps))
    write_csv(os.path.join(args.out, f"{name}.csv"), rows)


def median_of(values):
    try:
        nums = [float(v) for v in values]
    except ValueError:
        return values[0]
    m = statistics.median(nums)
    return str(int(m)) if all(v == int(v) for v in nums) and m == int(m) else f"{m:.4f}"


def aggregate(rows):
    """One row per key with the median of every column over the repetitions."""
    return {k: median_of([r[k] for r in rows]) for k in rows[0]}


def cmd_run(args):
    os.makedirs(args.out, exist_ok=True)
    exps = experiments(args.file_mb, args.ops)
    for name, runs in exps.items():
        if args.only and name not in args.only:
            continue
        rows, raw_rows, series_rows = [], [], []
        for idx, params in enumerate(runs):
            reps, rep_series = [], {}
            for rep in range(args.reps):
                print(f"[{name}] {idx + 1}/{len(runs)} rep {rep + 1}/{args.reps} {params}", file=sys.stderr, flush=True)
                res = run_once(args.bin, dict(params, seed=rep + 1), args.dir, args.data)
                row = {**params, **{k: v for k, v in res.items() if k != "series"}}
                reps.append(row)
                raw_rows.append({"config": idx, "rep": rep + 1, **row})
                for s in res["series"]:
                    rep_series.setdefault(s["ops"], []).append(s)
            rows.append(aggregate(reps))
            for window in rep_series.values():
                series_rows.append({"run": idx, **params, **aggregate(window)})
        write_csv(os.path.join(args.out, f"{name}.csv"), rows)
        write_csv(os.path.join(args.out, f"{name}_runs.csv"), raw_rows)
        write_csv(os.path.join(args.out, f"{name}_series.csv"), series_rows)
    if not args.only or "compare" in args.only:
        run_compare(args, "compare", compare_runs(args.compare_mb))
    if not args.only or "hotregion" in args.only:
        run_compare(args, "hotregion", hot_runs(args.hot_mb))
    if not args.only or "memory" in args.only:
        run_compare(args, "memory", memory_runs(args.compare_mb))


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


def plot_sequential(plt, out_dir, name):
    summary = os.path.join(out_dir, f"{name}.csv")
    if not os.path.exists(summary):
        return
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
    fig.savefig(os.path.join(out_dir, f"{name}.pdf"))
    plt.close(fig)


def plot_memory(plt, out_dir, rows):
    """Peak memory against the file size; compio on one thread, as the other libraries."""
    lines = {}
    for r in rows:
        if r["lib"] != "compio":
            lines.setdefault(r["lib"], []).append(r)
        elif r["threads"] == "1" and r["cache_blocks"] in ("16", "256", "4096"):
            mib = int(r["cache_blocks"]) * int(r["block"]) / 2**20
            lines.setdefault(f"compio, cache {mib:g} MiB", []).append(r)
    fig, axes = plt.subplots(1, 2, figsize=(9.6, 3.4), sharey=True)
    for ax, (col, label) in zip(axes, [("build_memory_mib", "writing"), ("read_memory_mib", "reading")]):
        for name, pts in lines.items():
            if name == "stdio":
                continue
            ax.plot([int(r["file_mb"]) for r in pts], [float(r[col]) for r in pts], label=name,
                    marker="o", markersize=4, linestyle="-" if name.startswith("compio") else "--")
        ax.set_xscale("log", base=2)
        ax.set_yscale("log")
        sizes = sorted({int(r["file_mb"]) for r in rows})
        ax.set_xticks(sizes, [str(size) for size in sizes])
        ax.set_xlabel("file size, MiB")
        ax.set_title(label, fontsize=10)
        ax.grid(alpha=0.3)
    axes[0].set_ylabel("peak memory, MiB")
    axes[1].legend(fontsize=7, loc="center left", bbox_to_anchor=(1, 0.5))
    fig.tight_layout()
    fig.savefig(os.path.join(out_dir, "memory.pdf"))
    plt.close(fig)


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

    for name in ("sequential", "cold"):
        plot_sequential(plt, args.out, name)

    summary = os.path.join(args.out, "compare.csv")
    if os.path.exists(summary):
        rows = read_csv(summary)
        names = [(r["lib"] if r["lib"] != "compio" else f"compio-{r['compressor']}") + (" cold" if r["cold"] == "1" else "")
                 for r in rows]
        fig, axes = plt.subplots(1, 4, figsize=(16.8, 3.4))
        for ax, (col, label, log) in zip(axes, [("ratio", "container (+ index) / logical size", False),
                                                ("seq_read_mib_s", "sequential read, MiB/s", False),
                                                ("rand_read_ops_s", "random 4 KiB read, ops/s", True),
                                                ("overwrite_ops_s", "random 4 KiB overwrite, ops/s", True)]):
            values = [float(r[col]) for r in rows]
            ax.bar(range(len(rows)), [max(v, 0) for v in values])
            ax.set_xticks(range(len(rows)))
            ax.set_xticklabels(names, rotation=45, ha="right", fontsize=7)
            ax.set_ylabel(label)
            if log:
                ax.set_yscale("log")
            ax.grid(alpha=0.3, axis="y")
        fig.tight_layout()
        fig.savefig(os.path.join(args.out, "compare.pdf"))
        plt.close(fig)

    summary = os.path.join(args.out, "memory.csv")
    if os.path.exists(summary):
        plot_memory(plt, args.out, read_csv(summary))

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
    run.add_argument("--reps", type=int, default=3, help="repetitions per configuration, median is reported")
    run.add_argument("--compare-mb", type=int, default=1024, help="file size of the library comparison")
    run.add_argument("--hot-mb", type=int, default=256, help="file size of the hot-region comparison")
    run.add_argument("--compare-bin", help="path to compare_libs; enables the compare experiment")
    run.add_argument("--only", nargs="*")
    run.set_defaults(func=cmd_run)
    plot = sub.add_parser("plot")
    plot.add_argument("--out", required=True)
    plot.set_defaults(func=cmd_plot)
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
