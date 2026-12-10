#!/usr/bin/env python3
"""Plot EXP7 CSVs, using only trials that passed correctness checks."""
import argparse
import csv
from collections import defaultdict
from pathlib import Path
from statistics import median

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt


MODES = ("software", "unordered", "ordered", "constant")
METRICS = (("compute", "Computation"), ("queue", "Enqueue to worker"),
           ("e2e", "Enqueue to sink"))


def save(fig, prefix, name):
    for extension in ("png", "pdf"):
        fig.savefig(f"{prefix}_{name}.{extension}", dpi=160)
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prefix", type=Path, help="Benchmark output prefix")
    args = parser.parse_args()
    prefix = args.prefix

    with open(f"{prefix}_summary.csv", newline="") as stream:
        trials = [row for row in csv.DictReader(stream) if row["status"] == "PASS"]
    if not trials:
        parser.error("No passing trials to plot")
    modes = [mode for mode in MODES if any(row["mode"] == mode for row in trials)]
    passing = {(row["mode"], row["trial"]) for row in trials}
    values = defaultdict(list)
    classes = defaultdict(list)
    with open(f"{prefix}_raw.csv", newline="") as stream:
        for row in csv.DictReader(stream):
            mode, trial = row["mode"], row["trial"]
            if (mode, trial) not in passing:
                continue
            for metric, _ in METRICS:
                value = int(row[f"{metric}_ns"])
                values[mode, metric].append(value)
                if mode in ("ordered", "constant"):
                    classes[mode, trial, metric, row["input_class"]].append(value)

    figure, axes = plt.subplots(1, 3, figsize=(12, 4), layout="constrained")
    for axis, (metric, title) in zip(axes, METRICS):
        for mode in modes:
            ordered = sorted(values[mode, metric])
            # Keep the complete analysis sample but cap plotted points for large PDFs.
            stride = max(1, (len(ordered) + 7999) // 8000)
            indices = list(range(0, len(ordered) - 1, stride)) + [len(ordered) - 1]
            axis.step([ordered[i] / 1000 for i in indices],
                      [(i + 1) / len(ordered) for i in indices], where="post", label=mode)
        axis.set(title=title, xlabel="Latency (µs)", ylabel="Empirical cumulative probability")
        axis.legend()
    save(figure, prefix, "distributions")

    figure, axes = plt.subplots(1, 3, figsize=(12, 4), layout="constrained")
    for axis, (metric, title) in zip(axes, METRICS):
        for mode in modes:
            points = [median(float(row[f"{metric}_{stat}_ns"]) / 1000
                             for row in trials if row["mode"] == mode)
                      for stat in ("median", "p95", "p99")]
            axis.plot(("Median", "P95", "P99"), points, "o-", label=mode)
        axis.set(title=title, ylabel="Median across trials (µs)")
        axis.legend()
    save(figure, prefix, "percentiles")

    figure, axes = plt.subplots(1, 3, figsize=(12, 4), layout="constrained")
    for axis, (metric, title) in zip(axes, METRICS):
        for mode in modes:
            rows = sorted((row for row in trials if row["mode"] == mode),
                          key=lambda row: int(row["trial"]))
            axis.plot([int(row["trial"]) for row in rows],
                      [float(row[f"{metric}_p99_ns"]) / 1000 for row in rows],
                      "o-", label=mode)
        axis.set(title=title, xlabel="Trial", ylabel="Trial P99 (µs)")
        axis.legend()
    save(figure, prefix, "variability")

    figure, axis = plt.subplots(figsize=(7, 4), layout="constrained")
    for mode in modes:
        rates = [float(row["events_per_s"]) for row in trials if row["mode"] == mode]
        axis.scatter([mode] * len(rates), rates, alpha=0.6)
        axis.scatter(mode, median(rates), marker="_", color="black", s=250)
    axis.set(ylabel="Events per second", title="Throughput by trial")
    save(figure, prefix, "throughput")

    if all(mode in modes for mode in ("ordered", "constant")):
        paired = sorted({row["trial"] for row in trials if row["mode"] == "ordered"}
                        & {row["trial"] for row in trials if row["mode"] == "constant"}, key=int)
        if not paired:
            return
        figure, axes = plt.subplots(1, 3, figsize=(12, 4), layout="constrained")
        for axis, (metric, title) in zip(axes, METRICS):
            for mode in ("ordered", "constant"):
                gaps = [(median(classes[mode, trial, metric, "1"])
                         - median(classes[mode, trial, metric, "0"])) / 1000
                        for trial in paired]
                axis.plot(list(map(int, paired)), gaps, "o-", label=mode)
            axis.axhline(0, color="grey", linewidth=1)
            axis.set(title=title, xlabel="Trial", ylabel="Class 1 − class 0 median (µs)")
            axis.legend()
        save(figure, prefix, "mitigation")


if __name__ == "__main__":
    main()
