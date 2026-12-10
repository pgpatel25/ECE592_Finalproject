#!/usr/bin/env python3
"""Plot Tokio/software and DLB ordered benchmark results from a CSV file."""

import argparse
import csv
import math
import sys
from collections import defaultdict
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt


WORKER_COUNTS = tuple(range(1, 17))
LATENCY_COLUMNS = {
    "average": "average_latency_ns",
    "p95": "p95_latency_ns",
    "p99": "p99_latency_ns",
}
BENCHMARK_NAMES = {
    "tokio": "Tokio/software",
    "tokio/software": "Tokio/software",
    "dlb": "DLB ordered",
    "dlb ordered": "DLB ordered",
}
COLORS = {
    "Tokio/software": "#2878b5",
    "DLB ordered": "#e87500",
}


def parse_args():
    parser = argparse.ArgumentParser(
        description="Compare Tokio/software and DLB ordered benchmark results."
    )
    parser.add_argument(
        "csv_file", type=Path, help="CSV containing benchmark measurements"
    )
    parser.add_argument(
        "-o",
        "--output",
        type=Path,
        default=Path("benchmark_comparison.png"),
        help="output image path (default: benchmark_comparison.png)",
    )
    parser.add_argument(
        "--latency",
        choices=LATENCY_COLUMNS,
        default="p99",
        help="latency statistic to graph (default: p99)",
    )
    return parser.parse_args()


def load_rows(csv_file, latency_column):
    rows_by_benchmark = defaultdict(dict)
    required = {
        "benchmark",
        "workers",
        latency_column,
        "throughput_events_sec",
    }

    with csv_file.open(newline="", encoding="utf-8-sig") as source:
        reader = csv.DictReader(source)
        missing = required - set(reader.fieldnames or ())
        if missing:
            raise ValueError(f"CSV is missing required columns: {', '.join(sorted(missing))}")

        for line_number, row in enumerate(reader, start=2):
            name = BENCHMARK_NAMES.get(row["benchmark"].strip().lower())
            if name is None:
                raise ValueError(
                    f"line {line_number}: benchmark must be Tokio/software or DLB ordered"
                )
            try:
                workers = int(row["workers"])
                latency_ns = float(row[latency_column])
                throughput = float(row["throughput_events_sec"])
            except (TypeError, ValueError) as error:
                raise ValueError(f"line {line_number}: invalid numeric value") from error

            if workers not in WORKER_COUNTS:
                continue
            if not math.isfinite(latency_ns) or latency_ns <= 0:
                raise ValueError(f"line {line_number}: latency must be a positive finite number")
            if not math.isfinite(throughput) or throughput <= 0:
                raise ValueError(
                    f"line {line_number}: throughput must be a positive finite number"
                )
            if workers in rows_by_benchmark[name]:
                raise ValueError(
                    f"line {line_number}: duplicate {name} result for {workers} workers"
                )

            rows_by_benchmark[name][workers] = (latency_ns, throughput)

    for benchmark in ("Tokio/software", "DLB ordered"):
        if not rows_by_benchmark[benchmark]:
            raise ValueError(f"CSV has no {benchmark} rows for workers {WORKER_COUNTS}")
    return rows_by_benchmark


def plot(rows_by_benchmark, latency_statistic, output):
    fig, (latency_ax, throughput_ax, speedup_ax) = plt.subplots(1, 3, figsize=(16, 4.8))

    for benchmark in ("Tokio/software", "DLB ordered"):
        measurements = rows_by_benchmark[benchmark]
        workers = [count for count in WORKER_COUNTS if count in measurements]
        latencies_us = [measurements[count][0] / 1_000 for count in workers]
        throughput = [measurements[count][1] for count in workers]
        color = COLORS[benchmark]

        latency_ax.plot(
            workers, latencies_us, marker="o", linewidth=2, label=benchmark, color=color
        )
        throughput_ax.plot(
            workers, throughput, marker="o", linewidth=2, label=benchmark, color=color
        )

    latency_ax.set(
        title=f"{latency_statistic.upper()} latency",
        xlabel="Worker threads",
        ylabel="Latency (µs)",
        xticks=WORKER_COUNTS,
    )
    throughput_ax.set(
        title="Throughput",
        xlabel="Worker threads",
        ylabel="Events per second",
        xticks=WORKER_COUNTS,
    )
    shared = sorted(set(rows_by_benchmark["Tokio/software"]) & set(rows_by_benchmark["DLB ordered"]))
    if not shared:
        raise ValueError("No matching worker counts for speedup comparison")
    speedups = [rows_by_benchmark["DLB ordered"][w][1] / rows_by_benchmark["Tokio/software"][w][1] for w in shared]
    speedup_ax.plot(shared, speedups, "o-", color=COLORS["DLB ordered"], label="DLB / Tokio throughput")
    speedup_ax.axhline(1, color="black", linestyle="--", label="Equal performance")
    speedup_ax.set(title="DLB throughput speedup", xlabel="Worker threads", ylabel="Speedup (×; above 1 favors DLB)", xticks=shared)
    speedup_ax.set_ylim(bottom=0)
    for w, ratio in zip(shared, speedups):
        print(f"{w} workers: DLB throughput speedup = {ratio:.3f}x")
    for axis in (latency_ax, throughput_ax, speedup_ax):
        axis.grid(True, alpha=0.3)
        axis.legend()

    fig.suptitle("Tokio/software vs. DLB ordered")
    fig.tight_layout()
    output.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(output, dpi=300, bbox_inches="tight")
    fig.savefig(output.with_suffix(".pdf"), bbox_inches="tight")
    print(f"Saved plot to {output}")


def main():
    args = parse_args()
    try:
        measurements = load_rows(args.csv_file, LATENCY_COLUMNS[args.latency])
        plot(measurements, args.latency, args.output)
    except (OSError, ValueError) as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
