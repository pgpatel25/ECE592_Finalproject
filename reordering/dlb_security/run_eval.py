#!/usr/bin/env python3
import csv
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path

TRIALS = 5
SAMPLES = 50000
ATTACKER_BASE_CPU = 0   # Pins to CPUs 0, 1, 2
VICTIM_BASE_CPU = 4     # Pins to CPUs 4, 5, 6 (disjoint from 0-2)
VICTIM_DURATION = 60    # Upper bound; terminated once attacker finishes
ATTACKER_TIMEOUT = 60   # Seconds before killing a hung attacker

CONDITIONS = [
    ("baseline_dlb0",       0, None, None),
    ("same_dlb0_steady",    0, 0,    "steady"),
    ("same_dlb0_burst",     0, 0,    "burst"),
    ("same_dlb0_heavy_var", 0, 0,    "heavy_var"),
    ("baseline_dlb1",       1, None, None),
    ("split_dlb1_steady",   1, 0,    "steady"),
    ("split_dlb1_burst",    1, 0,    "burst"),
]

SCRIPT_DIR = Path(__file__).resolve().parent
ATTACKER_BIN = SCRIPT_DIR / "dlb_attacker"
VICTIM_BIN = SCRIPT_DIR / "dlb_victim"
RESULTS_DIR = SCRIPT_DIR / "results"


def percentile(sorted_vals, p):
    if not sorted_vals:
        return 0.0
    idx = int(p * (len(sorted_vals) - 1))
    return float(sorted_vals[min(idx, len(sorted_vals) - 1)])


def load_latencies(csv_path):
    vals = []
    with open(csv_path, "r", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            vals.append(int(row["latency_ns"]))
    return vals


def run_trial(name, trial_idx, att_dev, vic_dev, vic_mode):
    csv_path = RESULTS_DIR / f"{name}_trial{trial_idx}.csv"
    if csv_path.exists():
        csv_path.unlink()

    vic_proc = None
    try:
        if vic_mode is not None:
            vic_cmd = [
                str(VICTIM_BIN),
                "-d", str(vic_dev),
                "-c", str(VICTIM_BASE_CPU),
                "-m", vic_mode,
                "-t", str(VICTIM_DURATION),
            ]
            vic_proc = subprocess.Popen(
                vic_cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            time.sleep(0.5)
            if vic_proc.poll() is not None:
                out, err = vic_proc.communicate()
                raise RuntimeError(
                    f"Victim exited early (rc={vic_proc.returncode}):\n"
                    f"  cmd: {' '.join(vic_cmd)}\n"
                    f"  stdout: {out.strip()}\n"
                    f"  stderr: {err.strip()}"
                )

        att_cmd = [
            str(ATTACKER_BIN),
            "-d", str(att_dev),
            "-c", str(ATTACKER_BASE_CPU),
            "-n", str(SAMPLES),
            "-o", str(csv_path),
        ]
        try:
            res = subprocess.run(
                att_cmd,
                capture_output=True,
                text=True,
                timeout=ATTACKER_TIMEOUT,
            )
        except subprocess.TimeoutExpired as e:
            raise RuntimeError(
                f"Attacker timed out after {ATTACKER_TIMEOUT}s:\n"
                f"  cmd: {' '.join(att_cmd)}\n"
                f"  stderr: {(e.stderr or '').strip()}"
            ) from e

        if res.returncode != 0 or not csv_path.exists():
            raise RuntimeError(
                f"Attacker failed (rc={res.returncode}, csv_exists={csv_path.exists()}):\n"
                f"  cmd: {' '.join(att_cmd)}\n"
                f"  stdout: {res.stdout.strip()}\n"
                f"  stderr: {res.stderr.strip()}"
            )

        if res.stderr.strip():
            print(f"  [stderr] {res.stderr.strip()}", file=sys.stderr)
        print(f"  [{name} | trial {trial_idx}/{TRIALS}] {res.stdout.strip()}", flush=True)

    finally:
        if vic_proc is not None and vic_proc.poll() is None:
            vic_proc.send_signal(signal.SIGTERM)
            try:
                vic_proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                vic_proc.kill()
                vic_proc.wait()

    time.sleep(0.3)
    vals = load_latencies(csv_path)
    if not vals:
        raise RuntimeError(f"CSV {csv_path} was created but contains 0 latency samples.")
    return vals


def summarize_trials(trial_lists):
    meds, p95s, p99s, s95s, s99s = [], [], [], [], []
    for vals in trial_lists:
        s = sorted(vals)
        m = percentile(s, 0.50)
        p95 = percentile(s, 0.95)
        p99 = percentile(s, 0.99)
        meds.append(m)
        p95s.append(p95)
        p99s.append(p99)
        s95s.append(p95 - m)
        s99s.append(p99 - m)
    return {
        "med_mean": statistics.mean(meds),
        "med_sd": statistics.stdev(meds) if len(meds) > 1 else 0.0,
        "p95_mean": statistics.mean(p95s),
        "p95_sd": statistics.stdev(p95s) if len(p95s) > 1 else 0.0,
        "p99_mean": statistics.mean(p99s),
        "p99_sd": statistics.stdev(p99s) if len(p99s) > 1 else 0.0,
        "s95_mean": statistics.mean(s95s),
        "s95_sd": statistics.stdev(s95s) if len(s95s) > 1 else 0.0,
        "s99_mean": statistics.mean(s99s),
        "s99_sd": statistics.stdev(s99s) if len(s99s) > 1 else 0.0,
    }


def main():
    RESULTS_DIR.mkdir(exist_ok=True)
    if not (ATTACKER_BIN.exists() and VICTIM_BIN.exists()):
        print(f"Binaries not found in {SCRIPT_DIR}. Run `make` first.", file=sys.stderr)
        sys.exit(1)

    all_stats = {}
    for name, att_dev, vic_dev, vic_mode in CONDITIONS:
        print(
            f"\n=== Condition: {name} (Attacker=/dev/dlb{att_dev} CPUs 0-2, "
            f"Victim={f'/dev/dlb{vic_dev} {vic_mode} CPUs 4-6' if vic_mode else 'None'}) ===",
            flush=True,
        )
        trial_lists = []
        for t in range(1, TRIALS + 1):
            trial_lists.append(run_trial(name, t, att_dev, vic_dev, vic_mode))
        all_stats[name] = summarize_trials(trial_lists)

    print("\n" + "=" * 124)
    print(f"{'Condition':<22} | {'Median (ns)':>18} | {'p95 (ns)':>18} | {'p99 (ns)':>18} | {'p95-p50 (ns)':>16} | {'p99-p50 (ns)':>16}")
    print("-" * 124)
    for name, _, _, _ in CONDITIONS:
        st = all_stats[name]
        print(
            f"{name:<22} | "
            f"{st['med_mean']:8.1f} +/- {st['med_sd']:5.1f} | "
            f"{st['p95_mean']:8.1f} +/- {st['p95_sd']:5.1f} | "
            f"{st['p99_mean']:8.1f} +/- {st['p99_sd']:5.1f} | "
            f"{st['s95_mean']:7.1f} +/- {st['s95_sd']:4.1f} | "
            f"{st['s99_mean']:7.1f} +/- {st['s99_sd']:4.1f}"
        )
    print("=" * 124)

    base0 = all_stats["baseline_dlb0"]
    base1 = all_stats["baseline_dlb1"]

    print("\n=== Matched-Baseline Hardware Attribution (Each Device vs. Its Own Idle Baseline) ===")
    for mode in ["steady", "burst"]:
        same = all_stats[f"same_dlb0_{mode}"]
        split = all_stats[f"split_dlb1_{mode}"]
        print(f"\nMode = {mode}:")
        for metric, label in [
            ("med_mean", "Median"),
            ("p95_mean", "p95"),
            ("p99_mean", "p99"),
            ("s95_mean", "p95-p50"),
            ("s99_mean", "p99-p50"),
        ]:
            d_same = same[metric] - base0[metric]
            d_split = split[metric] - base1[metric]
            pct_same = (d_same / base0[metric] * 100.0) if base0[metric] > 0 else 0.0
            pct_split = (d_split / base1[metric] * 100.0) if base1[metric] > 0 else 0.0
            disappears = (abs(d_same) > 0) and (abs(d_split) < 0.25 * abs(d_same))
            verdict = (
                "SHIFT DISAPPEARS ON /dev/dlb1 (DLB hardware interference)"
                if disappears
                else "Comparable or negligible shift across devices"
            )
            print(
                f"  {label:<8}: Same-DLB0 delta = {d_same:+8.1f} ns ({pct_same:+6.2f}%) | "
                f"Split-DLB1 delta = {d_split:+8.1f} ns ({pct_split:+6.2f}%) -> {verdict}"
            )

    summary_csv = RESULTS_DIR / "summary.csv"
    with open(summary_csv, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["condition", "med_mean_ns", "med_sd_ns",
                    "p95_mean_ns", "p95_sd_ns", "p99_mean_ns", "p99_sd_ns",
                    "s95_mean_ns", "s95_sd_ns", "s99_mean_ns", "s99_sd_ns"])
        for name, _, _, _ in CONDITIONS:
            st = all_stats[name]
            w.writerow([name, f"{st['med_mean']:.2f}", f"{st['med_sd']:.2f}",
                        f"{st['p95_mean']:.2f}", f"{st['p95_sd']:.2f}",
                        f"{st['p99_mean']:.2f}", f"{st['p99_sd']:.2f}",
                        f"{st['s95_mean']:.2f}", f"{st['s95_sd']:.2f}",
                        f"{st['s99_mean']:.2f}", f"{st['s99_sd']:.2f}"])
    print(f"\nSaved per-trial traces and summary table to {RESULTS_DIR}/")


if __name__ == "__main__":
    main()