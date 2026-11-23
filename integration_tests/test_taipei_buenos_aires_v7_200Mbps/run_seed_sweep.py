#!/usr/bin/env python3
"""V7 與 V7 + A/B 的多 seed 比較。

沿用 run_test.sh 已產生的 temp/gen_data 與 temp/runs 設定，只改
config_ns3.properties 的 simulation_seed（決定 GSL random-loss 實際丟哪些封包，
進而改變 TCP 狀態與換手時遇到的 Recovery）。ns-3 參數與 step_3_run.py 共用
build_ns3_arguments()，兩組 V7 仍只差 A/B 開關。

輸出：
  temp/runs_seed/<run>_seed<N>/            每個 seed 的 run
  temp/pdf/comparison/v7_ab_seed_runs.csv  每個 run 一列
  temp/pdf/comparison/v7_ab_seed_sweep.csv 每個 variant 的彙總
原始 seed（run_test.sh 的 temp/runs）也會一起列入。
"""

import argparse
import csv
import re
import shutil
import statistics
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

from compare_v7_ab import read_windows, summarize_console
from run_list import get_tcp_run_list, simulation_end_time_ns
from step_3_run import build_ns3_arguments

TEST_DIR = Path(__file__).resolve().parent
SIMULATOR_DIR = TEST_DIR / "../../ns3-sat-sim/simulator"
VARIANTS = ("v7", "v7_ab")
SEED_PATTERN = re.compile(r"^simulation_seed=(\d+)\s*$", re.M)


def parse_args():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seeds", type=int, nargs="+", default=[1, 2, 3, 4, 5])
    parser.add_argument("--jobs", type=int, default=5)
    parser.add_argument("--analyze-only", action="store_true")
    return parser.parse_args()


def base_runs():
    runs = {run["variant"]: run for run in get_tcp_run_list() if run["variant"] in VARIANTS}
    for variant in VARIANTS:
        config = TEST_DIR / "temp/runs" / runs[variant]["name"] / "config_ns3.properties"
        if not config.exists():
            raise SystemExit("Missing " + str(config) + "; run ./run_test.sh first")
    return runs


def prepare_run(run, seed):
    source = TEST_DIR / "temp/runs" / run["name"]
    target = TEST_DIR / "temp/runs_seed" / (run["name"] + f"_seed{seed}")
    if target.exists():
        shutil.rmtree(target)
    (target / "logs_ns3").mkdir(parents=True)
    config = (source / "config_ns3.properties").read_text(encoding="utf-8")
    if not SEED_PATTERN.search(config):
        raise ValueError("simulation_seed not found in " + str(source))
    (target / "config_ns3.properties").write_text(
        SEED_PATTERN.sub(f"simulation_seed={seed}", config), encoding="utf-8"
    )
    for name in ("schedule.csv", run["random_loss_schedule_filename"]):
        shutil.copy2(source / name, target / name)
    return target


def run_simulation(run, run_dir):
    log_prefix, arguments = build_ns3_arguments(run)
    console = run_dir / "logs_ns3/console.txt"
    command = (
        log_prefix
        + './ns3 run --no-build "main_satnet --run_dir='
        + str(run_dir)
        + arguments
        + '"'
    )
    with console.open("w", encoding="utf-8") as output:
        result = subprocess.run(
            command, shell=True, cwd=SIMULATOR_DIR, stdout=output, stderr=subprocess.STDOUT
        )
    (run_dir / "logs_ns3/simulation_exit_code.txt").write_text(str(result.returncode) + "\n")
    return result.returncode


def read_seed(run_dir):
    config = (run_dir / "config_ns3.properties").read_text(encoding="utf-8")
    return int(SEED_PATTERN.search(config).group(1))


def read_throughput_mbps(run_dir):
    with (run_dir / "logs_ns3/tcp_flows.csv").open(newline="", encoding="utf-8") as flows:
        row = next(csv.reader(flows))
    return int(row[7]) * 8.0 / (simulation_end_time_ns / 1e9) / 1e6


def analyze(runs):
    windows = read_windows(TEST_DIR / "templates/template_gsl_random_loss_schedule.csv")
    rows = []
    for variant in VARIANTS:
        name = runs[variant]["name"]
        run_dirs = [TEST_DIR / "temp/runs" / name] + sorted(
            (TEST_DIR / "temp/runs_seed").glob(name + "_seed*")
        )
        for run_dir in run_dirs:
            logs = run_dir / "logs_ns3"
            if (logs / "finished.txt").read_text().strip() != "Yes":
                raise ValueError("Simulation did not finish: " + str(run_dir))
            summary, outside_times = summarize_console(logs / "console.txt", windows)
            rows.append(
                {
                    "variant": variant,
                    "seed": read_seed(run_dir),
                    "throughput_mbps": round(read_throughput_mbps(run_dir), 3),
                    **summary,
                    "outside_assist_times_s": " ".join("%.3f" % t for t in outside_times),
                }
            )

    output_dir = TEST_DIR / "temp/pdf/comparison"
    output_dir.mkdir(parents=True, exist_ok=True)
    run_fields = list(rows[0].keys())
    with (output_dir / "v7_ab_seed_runs.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=run_fields)
        writer.writeheader()
        writer.writerows(rows)

    by_seed = {}
    for row in rows:
        by_seed.setdefault(row["seed"], {})[row["variant"]] = row
    paired = [pair for pair in by_seed.values() if set(pair) == set(VARIANTS)]
    deltas = [p["v7_ab"]["throughput_mbps"] - p["v7"]["throughput_mbps"] for p in paired]

    aggregate = []
    for variant in VARIANTS:
        selected = [row for row in rows if row["variant"] == variant]
        throughput = [row["throughput_mbps"] for row in selected]
        aggregate.append(
            {
                "variant": variant,
                "seeds": len(selected),
                "throughput_mean_mbps": round(statistics.mean(throughput), 3),
                "throughput_stdev_mbps": round(statistics.stdev(throughput), 3)
                if len(throughput) > 1
                else "",
                "ml_decisions": sum(row["ml_decisions"] for row in selected),
                "ml_ready": sum(row["ml_ready"] for row in selected),
                "assists": sum(row["assists"] for row in selected),
                "assists_in_window": sum(row["assists_in_window"] for row in selected),
                "assists_outside": sum(row["assists_outside"] for row in selected),
                "decisions_outside": sum(row["decisions_outside"] for row in selected),
                "path_resets": sum(row["path_resets"] for row in selected),
                "retracted_losses": sum(row["retracted_losses"] for row in selected),
            }
        )
    with (output_dir / "v7_ab_seed_sweep.csv").open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=list(aggregate[0].keys()))
        writer.writeheader()
        writer.writerows(aggregate)

    writer = csv.DictWriter(sys.stdout, fieldnames=run_fields)
    writer.writeheader()
    writer.writerows(rows)
    print()
    writer = csv.DictWriter(sys.stdout, fieldnames=list(aggregate[0].keys()))
    writer.writeheader()
    writer.writerows(aggregate)
    if deltas:
        print(
            "paired throughput delta v7_ab - v7 (Mbps): mean=%.3f min=%.3f max=%.3f n=%d"
            % (statistics.mean(deltas), min(deltas), max(deltas), len(deltas))
        )
    print("Wrote " + str(output_dir / "v7_ab_seed_runs.csv"))
    print("Wrote " + str(output_dir / "v7_ab_seed_sweep.csv"))


def main():
    args = parse_args()
    runs = base_runs()
    if not args.analyze_only:
        jobs = []
        for seed in args.seeds:
            for variant in VARIANTS:
                jobs.append((runs[variant], prepare_run(runs[variant], seed)))
        print(f"Running {len(jobs)} simulations, at most {args.jobs} in parallel", flush=True)
        failed = []
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = {pool.submit(run_simulation, run, d): d for run, d in jobs}
            for future in as_completed(futures):
                run_dir = futures[future]
                code = future.result()
                print(f"Finished {run_dir.name}: exit={code}", flush=True)
                if code != 0:
                    failed.append(run_dir.name)
        if failed:
            raise SystemExit("Failed runs: " + ", ".join(failed))
    analyze(runs)


if __name__ == "__main__":
    main()
