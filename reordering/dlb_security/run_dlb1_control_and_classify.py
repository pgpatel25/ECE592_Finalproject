#!/usr/bin/env python3
"""
1. Runs the two missing /dev/dlb1 control baselines (baseline_dlb1, split_dlb1_steady)
   using the exact same CPU pinning (Attacker=0-2, Victim=4-6).
2. Prints the corrected Same-DLB0 vs. Split-DLB1 attribution table (comparing each
   device against its own baseline to cancel cross-socket UPI latency).
3. Evaluates sliding-window Workload Fingerprinting accuracy on the saved CSV traces:
   - Binary: Workload A (steady) vs. Workload B (heavy_var)
   - 4-class: idle vs. steady vs. burst vs. heavy_var
"""
import csv
import math
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
ATTACKER_BIN = SCRIPT_DIR / "dlb_attacker"
VICTIM_BIN = SCRIPT_DIR / "dlb_victim"
RESULTS_DIR = SCRIPT_DIR / "results"

TRIALS = 5
SAMPLES = 50000
ATTACKER_BASE_CPU = 0
VICTIM_BASE_CPU = 4
VICTIM_DURATION = 60
ATTACKER_TIMEOUT = 60
WINDOW_SIZE = 1000  # 1,000 probes (~1.5 ms) per classification window

EXTRA_CONDITIONS = [
    ("baseline_dlb1",     1, None, None),
    ("split_dlb1_steady", 1, 0,    "steady"),
]

ALL_CONDITIONS = [
    "baseline_dlb0",
    "same_dlb0_steady",
    "same_dlb0_burst",
    "same_dlb0_heavy_var",
    "baseline_dlb1",
    "split_dlb1_steady",
    "split_dlb1_burst",
]


def percentile(sorted_vals, p):
    idx = int(p * (len(sorted_vals) - 1))
    return float(sorted_vals[min(idx, len(sorted_vals) - 1)])


def load_latencies(csv_path):
    with open(csv_path, "r", newline="") as f:
        return [int(row["latency_ns"]) for row in csv.DictReader(f)]


def run_trial(name, trial_idx, att_dev, vic_dev, vic_mode):
    csv_path = RESULTS_DIR / f"{name}_trial{trial_idx}.csv"
    vic_proc = None
    try:
        if vic_mode is not None:
            vic_proc = subprocess.Popen(
                [str(VICTIM_BIN), "-d", str(vic_dev), "-c", str(VICTIM_BASE_CPU),
                 "-m", vic_mode, "-t", str(VICTIM_DURATION)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            time.sleep(0.5)
            if vic_proc.poll() is not None:
                out, err = vic_proc.communicate()
                raise RuntimeError(f"Victim failed: {out} {err}")

        res = subprocess.run(
            [str(ATTACKER_BIN), "-d", str(att_dev), "-c", str(ATTACKER_BASE_CPU),
             "-n", str(SAMPLES), "-o", str(csv_path)],
            capture_output=True, text=True, timeout=ATTACKER_TIMEOUT,
        )
        if res.returncode != 0 or not csv_path.exists():
            raise RuntimeError(f"Attacker failed (rc={res.returncode}): {res.stderr}")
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


def summarize(name):
    meds, p95s, p99s, s95s, s99s = [], [], [], [], []
    for t in range(1, TRIALS + 1):
        vals = sorted(load_latencies(RESULTS_DIR / f"{name}_trial{t}.csv"))
        m = percentile(vals, 0.50)
        p95 = percentile(vals, 0.95)
        p99 = percentile(vals, 0.99)
        meds.append(m)
        p95s.append(p95)
        p99s.append(p99)
        s95s.append(p95 - m)
        s99s.append(p99 - m)
    return {
        "med": statistics.mean(meds), "med_sd": statistics.stdev(meds),
        "p95": statistics.mean(p95s), "p95_sd": statistics.stdev(p95s),
        "p99": statistics.mean(p99s), "p99_sd": statistics.stdev(p99s),
        "s95": statistics.mean(s95s), "s95_sd": statistics.stdev(s95s),
        "s99": statistics.mean(s99s), "s99_sd": statistics.stdev(s99s),
    }


def extract_windows(name, trials):
    feats = []
    for t in trials:
        vals = load_latencies(RESULTS_DIR / f"{name}_trial{t}.csv")
        for i in range(0, len(vals) - WINDOW_SIZE + 1, WINDOW_SIZE):
            w = sorted(vals[i:i + WINDOW_SIZE])
            m = percentile(w, 0.50)
            p95 = percentile(w, 0.95)
            p99 = percentile(w, 0.99)
            feats.append((m, p95 - m, p99 - m))
    return feats


def eval_nearest_centroid(class_names):
    """Leave-one-trial-out cross-validation with standardized nearest-centroid classifier."""
    correct = 0
    total = 0
    conf = {c: {c2: 0 for c2 in class_names} for c in class_names}

    for test_trial in range(1, TRIALS + 1):
        train_trials = [t for t in range(1, TRIALS + 1) if t != test_trial]
        train_by_class = {c: extract_windows(c, train_trials) for c in class_names}
        all_train = [x for xs in train_by_class.values() for x in xs]

        # Standardize features on training fold only
        means = [statistics.mean(x[d] for x in all_train) for d in range(3)]
        stds = [max(statistics.stdev(x[d] for x in all_train), 1e-6) for d in range(3)]

        centroids = {}
        for c, xs in train_by_class.items():
            centroids[c] = [
                statistics.mean((x[d] - means[d]) / stds[d] for x in xs)
                for d in range(3)
            ]

        for true_c in class_names:
            for x in extract_windows(true_c, [test_trial]):
                z = [(x[d] - means[d]) / stds[d] for d in range(3)]
                pred_c = min(
                    class_names,
                    key=lambda c: sum((z[d] - centroids[c][d]) ** 2 for d in range(3)),
                )
                conf[true_c][pred_c] += 1
                total += 1
                if pred_c == true_c:
                    correct += 1

    return correct, total, conf


def eval_gnb(class_names):
    """Leave-one-trial-out cross-validation with Gaussian Naive Bayes."""
    correct = 0
    total = 0
    conf = {c: {c2: 0 for c2 in class_names} for c in class_names}

    for test_trial in range(1, TRIALS + 1):
        train_trials = [t for t in range(1, TRIALS + 1) if t != test_trial]
        params = {}
        for c in class_names:
            xs = extract_windows(c, train_trials)
            params[c] = [
                (
                    statistics.mean(x[d] for x in xs),
                    max(statistics.variance(x[d] for x in xs), 1e-9),
                )
                for d in range(3)
            ]

        for true_c in class_names:
            for x in extract_windows(true_c, [test_trial]):
                best_c = None
                best_ll = -float("inf")
                for c in class_names:
                    ll = 0.0
                    for d in range(3):
                        mu, var = params[c][d]
                        ll += -0.5 * math.log(2.0 * math.pi * var) - ((x[d] - mu) ** 2) / (2.0 * var)
                    if ll > best_ll:
                        best_ll = ll
                        best_c = c
                conf[true_c][best_c] += 1
                total += 1
                if best_c == true_c:
                    correct += 1

    return correct, total, conf


def print_confusion_matrix(classes, conf):
    short = {
        "baseline_dlb0": "idle",
        "same_dlb0_steady": "steady",
        "same_dlb0_burst": "burst",
        "same_dlb0_heavy_var": "heavy_var",
    }
    print("    " + f"{'':<12}" + "".join(f"{short[c]:>12}" for c in classes))
    for r in classes:
        print("    " + f"{short[r]:<12}" + "".join(f"{conf[r][c]:>12d}" for c in classes))


def main():
    for name, att_dev, vic_dev, vic_mode in EXTRA_CONDITIONS:
        if all((RESULTS_DIR / f"{name}_trial{t}.csv").exists() for t in range(1, TRIALS + 1)):
            print(f"[skip] {name} traces already exist.")
            continue
        print(f"\n=== Running missing control: {name} ===", flush=True)
        for t in range(1, TRIALS + 1):
            run_trial(name, t, att_dev, vic_dev, vic_mode)

    stats = {name: summarize(name) for name in ALL_CONDITIONS}

    print("\n" + "=" * 116)
    print(f"{'Condition':<22} | {'Median (ns)':>16} | {'p95 (ns)':>16} | {'p99 (ns)':>16} | {'p95-p50 (ns)':>14} | {'p99-p50 (ns)':>14}")
    print("-" * 116)
    for name in ALL_CONDITIONS:
        s = stats[name]
        print(f"{name:<22} | {s['med']:7.1f} +/- {s['med_sd']:4.1f} | "
              f"{s['p95']:7.1f} +/- {s['p95_sd']:4.1f} | {s['p99']:7.1f} +/- {s['p99_sd']:4.1f} | "
              f"{s['s95']:6.1f} +/- {s['s95_sd']:4.1f} | {s['s99']:6.1f} +/- {s['s99_sd']:4.1f}")
    print("=" * 116)

    print("\n=== Matched-Baseline Hardware Attribution (Each Device vs. Its Own Idle Baseline) ===")
    for mode in ["steady", "burst"]:
        d0_med = stats[f"same_dlb0_{mode}"]["med"] - stats["baseline_dlb0"]["med"]
        d1_med = stats[f"split_dlb1_{mode}"]["med"] - stats["baseline_dlb1"]["med"]
        d0_s95 = stats[f"same_dlb0_{mode}"]["s95"] - stats["baseline_dlb0"]["s95"]
        d1_s95 = stats[f"split_dlb1_{mode}"]["s95"] - stats["baseline_dlb1"]["s95"]
        d0_s99 = stats[f"same_dlb0_{mode}"]["s99"] - stats["baseline_dlb0"]["s99"]
        d1_s99 = stats[f"split_dlb1_{mode}"]["s99"] - stats["baseline_dlb1"]["s99"]
        print(f"\nMode = {mode}:")
        print(f"  Median shift   : Same-DLB0 = {d0_med:+7.1f} ns | Split-DLB1 = {d1_med:+7.1f} ns")
        print(f"  p95-p50 spread : Same-DLB0 = {d0_s95:+7.1f} ns | Split-DLB1 = {d1_s95:+7.1f} ns")
        print(f"  p99-p50 spread : Same-DLB0 = {d0_s99:+7.1f} ns | Split-DLB1 = {d1_s99:+7.1f} ns")

    print(f"\n=== Workload Fingerprinting (Leave-One-Trial-Out CV, {WINDOW_SIZE}-sample windows ~1.5 ms) ===")
    classes2 = ["same_dlb0_steady", "same_dlb0_heavy_var"]
    classes4 = ["baseline_dlb0", "same_dlb0_steady", "same_dlb0_burst", "same_dlb0_heavy_var"]

    c2_nc, t2_nc, _ = eval_nearest_centroid(classes2)
    c2_gnb, t2_gnb, _ = eval_gnb(classes2)
    print(f"  Binary (steady vs. heavy_var) Nearest-Centroid : {c2_nc}/{t2_nc} = {100.0 * c2_nc / t2_nc:.2f}% (random = 50.0%)")
    print(f"  Binary (steady vs. heavy_var) Gaussian NB      : {c2_gnb}/{t2_gnb} = {100.0 * c2_gnb / t2_gnb:.2f}% (random = 50.0%)")

    c4_nc, t4_nc, conf4_nc = eval_nearest_centroid(classes4)
    c4_gnb, t4_gnb, conf4_gnb = eval_gnb(classes4)
    print(f"  4-Class (idle/steady/burst/heavy_var) Nearest-Centroid : {c4_nc}/{t4_nc} = {100.0 * c4_nc / t4_nc:.2f}% (random = 25.0%)")
    print("  4-Class Nearest-Centroid Confusion Matrix (rows=true, cols=pred):")
    print_confusion_matrix(classes4, conf4_nc)

    print(f"  4-Class (idle/steady/burst/heavy_var) Gaussian NB      : {c4_gnb}/{t4_gnb} = {100.0 * c4_gnb / t4_gnb:.2f}% (random = 25.0%)")
    print("  4-Class Gaussian NB Confusion Matrix (rows=true, cols=pred):")
    print_confusion_matrix(classes4, conf4_gnb)

    summary_csv = RESULTS_DIR / "summary.csv"
    with open(summary_csv, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow([
            "condition", "med_mean_ns", "med_sd_ns",
            "p95_mean_ns", "p95_sd_ns", "p99_mean_ns", "p99_sd_ns",
            "s95_mean_ns", "s95_sd_ns", "s99_mean_ns", "s99_sd_ns",
        ])
        for name in ALL_CONDITIONS:
            s = stats[name]
            w.writerow([
                name, f"{s['med']:.2f}", f"{s['med_sd']:.2f}",
                f"{s['p95']:.2f}", f"{s['p95_sd']:.2f}",
                f"{s['p99']:.2f}", f"{s['p99_sd']:.2f}",
                f"{s['s95']:.2f}", f"{s['s95_sd']:.2f}",
                f"{s['s99']:.2f}", f"{s['s99_sd']:.2f}",
            ])
    print(f"\nUpdated {summary_csv} with all {len(ALL_CONDITIONS)} conditions.")


if __name__ == "__main__":
    main()