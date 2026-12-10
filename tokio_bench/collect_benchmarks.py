#!/usr/bin/env python3
"""Run both ordered benchmarks for 1..16 workers and update their results CSV."""

import argparse
import csv
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


WORKERS = range(1, 17)
CSV_FIELDS = (
    "benchmark",
    "workers",
    "average_latency_ns",
    "p95_latency_ns",
    "p99_latency_ns",
    "throughput_events_sec",
)
BENCHMARKS = ("Tokio/software", "DLB ordered")
ALIASES = {
    "tokio": "Tokio/software",
    "tokio/software": "Tokio/software",
    "dlb": "DLB ordered",
    "dlb ordered": "DLB ordered",
}
METRIC_PATTERNS = {
    "average_latency_ns": re.compile(r"Average latency:\s*([0-9.]+)\s*ns"),
    "p95_latency_ns": re.compile(r"p95 latency:\s*([0-9.]+)\s*ns"),
    "p99_latency_ns": re.compile(r"p99 latency:\s*([0-9.]+)\s*ns"),
    "throughput_events_sec": re.compile(
        r"Total throughput:\s*([0-9.]+)\s*events/sec"
    ),
}


def parse_args():
    project_dir = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(
        description="Build and run Tokio and DLB ordered benchmarks for workers 1..16."
    )
    parser.add_argument(
        "--csv",
        type=Path,
        default=project_dir / "benchmark_results.csv",
        help="results CSV to update (default: tokio_bench/benchmark_results.csv)",
    )
    parser.add_argument(
        "--tokio-bin",
        type=Path,
        default=project_dir / "target/release/tokio_bench",
        help="Tokio benchmark executable",
    )
    parser.add_argument(
        "--dlb-bin",
        type=Path,
        default=project_dir.parent / "reordering/dlb_bench/dlb_ordered_bench",
        help="DLB benchmark executable",
    )
    parser.add_argument(
        "--skip-build",
        action="store_true",
        help="use existing benchmark executables without building them",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=75,
        help="maximum seconds for each run (default: 75)",
    )
    return parser.parse_args()


def run_command(command, cwd=None, timeout=120):
    print("+", " ".join(map(str, command)), flush=True)
    completed = subprocess.run(
        list(map(str, command)),
        cwd=cwd,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=timeout,
        check=False,
    )
    if completed.returncode:
        if completed.stdout:
            print(completed.stdout, file=sys.stderr, end="")
        if completed.stderr:
            print(completed.stderr, file=sys.stderr, end="")
        raise RuntimeError(f"Command failed with exit status {completed.returncode}")
    return completed.stdout


def build_benchmarks(project_dir):
    cargo = shutil.which("cargo") or Path.home() / ".cargo/bin/cargo"
    run_command(
        [
            cargo,
            "build",
            "--release",
            "--manifest-path",
            project_dir / "Cargo.toml",
        ]
    )
    run_command(["make", "-C", project_dir.parent / "reordering/dlb_bench"])


def parse_metrics(output):
    metrics = {}
    for column, pattern in METRIC_PATTERNS.items():
        match = pattern.search(output)
        if match is None:
            raise ValueError(f"Benchmark output did not contain {column}")
        value = float(match.group(1))
        if not math.isfinite(value) or value <= 0:
            raise ValueError(f"Benchmark reported invalid {column}: {value}")
        metrics[column] = value
    return metrics


def run_benchmark(binary, workers, timeout):
    try:
        completed = subprocess.run(
            [str(binary), "-w", str(workers)],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
            check=False,
        )
    except subprocess.TimeoutExpired as error:
        raise RuntimeError(f"{binary} timed out at {timeout:g} seconds") from error

    if completed.returncode:
        if completed.stdout:
            print(completed.stdout, file=sys.stderr, end="")
        if completed.stderr:
            print(completed.stderr, file=sys.stderr, end="")
        raise RuntimeError(
            f"{binary} with {workers} workers failed "
            f"with exit status {completed.returncode}"
        )
    if "Ordering PASS:" not in completed.stdout:
        raise ValueError("Benchmark did not pass ordering validation")
    return parse_metrics(completed.stdout)


def read_existing_rows(csv_path, replacement_keys):
    if not csv_path.exists():
        return []

    rows = []
    seen = set()
    with csv_path.open(newline="", encoding="utf-8-sig") as source:
        reader = csv.DictReader(source)
        missing = set(CSV_FIELDS) - set(reader.fieldnames or ())
        if missing:
            raise ValueError(
                f"Existing CSV is missing columns: {', '.join(sorted(missing))}"
            )
        for line_number, row in enumerate(reader, start=2):
            try:
                benchmark = ALIASES[row["benchmark"].strip().lower()]
                workers = int(row["workers"])
            except (KeyError, AttributeError, TypeError, ValueError) as error:
                raise ValueError(f"Existing CSV has invalid row {line_number}") from error

            key = (benchmark, workers)
            if key in seen and key not in replacement_keys:
                raise ValueError(
                    f"Existing CSV has duplicate {benchmark} result for {workers} workers"
                )
            seen.add(key)
            if key not in replacement_keys:
                rows.append({field: row[field] for field in CSV_FIELDS})
    return rows


def write_results(csv_path, new_rows):
    replacement_keys = {
        (row["benchmark"], row["workers"]) for row in new_rows
    }
    rows = read_existing_rows(csv_path, replacement_keys)
    rows.extend(new_rows)
    order = {benchmark: index for index, benchmark in enumerate(BENCHMARKS)}
    rows.sort(key=lambda row: (order[row["benchmark"]], int(row["workers"])))

    csv_path.parent.mkdir(parents=True, exist_ok=True)
    temporary_path = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w",
            newline="",
            encoding="utf-8",
            dir=csv_path.parent,
            delete=False,
        ) as destination:
            temporary_path = Path(destination.name)
            writer = csv.DictWriter(destination, fieldnames=CSV_FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        os.replace(temporary_path, csv_path)
    finally:
        if temporary_path is not None and temporary_path.exists():
            temporary_path.unlink()


def main():
    args = parse_args()
    if args.timeout <= 0:
        print("Error: --timeout must be positive", file=sys.stderr)
        return 2

    project_dir = Path(__file__).resolve().parent
    try:
        if not args.skip_build:
            build_benchmarks(project_dir)
        for binary in (args.tokio_bin, args.dlb_bin):
            if not binary.is_file():
                raise FileNotFoundError(f"Benchmark executable not found: {binary}")

        results = []
        for workers in WORKERS:
            print(f"Running both benchmarks with {workers} worker(s)...", flush=True)
            for benchmark, binary in (
                ("Tokio/software", args.tokio_bin),
                ("DLB ordered", args.dlb_bin),
            ):
                print(f"  {benchmark}", flush=True)
                metrics = run_benchmark(binary, workers, args.timeout)
                results.append(
                    {
                        "benchmark": benchmark,
                        "workers": workers,
                        **metrics,
                    }
                )

        write_results(args.csv, results)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1

    print(f"Updated {args.csv} with both benchmarks for workers 1..16.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
