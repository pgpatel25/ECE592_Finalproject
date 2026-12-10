#!/usr/bin/env python3
"""Plot probe latency distributions and per-trial p99 comparisons."""
import argparse
import csv
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt


CONDITIONS = ("idle", "normal", "variable", "unordered")
METRICS = (("queue", "Enqueue to worker dequeue"), ("e2e", "Enqueue to sink dequeue"))


def read_csv(path):
    with path.open(newline="") as stream:
        return list(csv.DictReader(stream))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path, help="EXP6 output prefix")
    args = parser.parse_args()
    summary = read_csv(Path(f"{args.prefix}_summary.csv"))
    probe = {
        (row["backend"], row["trial"], row["condition"]): row
        for row in summary if row["workload"] == "probe" and row["status"] == "PASS"
    }
    raw = read_csv(Path(f"{args.prefix}_raw.csv"))
    fig, axes = plt.subplots(2, 2, figsize=(11, 7), constrained_layout=True)

    for (metric, label), (cdf, comparison) in zip(METRICS, axes):
        for index, condition in enumerate(CONDITIONS):
            values = sorted(
                int(row[f"{metric}_ns"]) / 1000
                for row in raw
                if row["workload"] == "probe"
                and row["condition"] == condition
                and (row["backend"], row["trial"], condition) in probe
                and row[f"{metric}_ns"]
            )
            if values:
                cdf.step(values, [(i + 1) / len(values) for i in range(len(values))],
                         where="post", color=f"C{index}", label=condition)
            p99 = [int(row[f"{metric}_p99_ns"]) / 1000
                   for row in probe.values() if row["condition"] == condition]
            comparison.scatter([index] * len(p99), p99, color=f"C{index}", alpha=0.65)

        cdf.set(xlabel=f"{label} (µs)", ylabel="Empirical cumulative probability")
        if cdf.lines:
            cdf.legend()
        comparison.set(xticks=range(len(CONDITIONS)), xticklabels=CONDITIONS,
                       ylabel=f"{label} p99 (µs)")
        for axis in (cdf, comparison):
            axis.grid(alpha=0.25)

    backend = summary[0]["backend"] if summary else "no trials"
    fig.suptitle(f"EXP6 probe latency ({backend})")
    fig.savefig(f"{args.prefix}_latency.png", dpi=160)


if __name__ == "__main__":
    main()
