"""摘要四組 run 的吞吐量，以及 V7 與 V7 + A/B 的 ML normal-loss 決策。

每個 HarpV7MlDecision 依時間分成兩類：
  in_window  : 落在排程式 GSL random-loss 視窗 [start, end + slack) 內
  outside    : 其餘時間（queue、handover 或 reordering 造成的 normal loss）
outside 的 assisted=1 次數就是「把非隨機丟包當成隨機丟包」的近似指標。
slack 涵蓋 random drop 到 sender 進入 Recovery 的偵測延遲；這只是時間上的
歸因，不是逐封包的 ground truth。
"""

import csv
import re
import sys
from pathlib import Path

from run_list import get_tcp_run_list, simulation_end_time_ns, variant_labels

DETECTION_SLACK_NS = 1_000_000_000
TIME_PATTERN = re.compile(r"\+(\d+(?:\.\d+)?)s")
FIELD_PATTERN = re.compile(r"(\w+)=(\S+)")

test_dir = Path(__file__).resolve().parent


def read_windows(path):
    with Path(path).open(newline="", encoding="utf-8") as schedule_file:
        return [
            (int(row["start_ns"]), int(row["end_ns"]) + DETECTION_SLACK_NS)
            for row in csv.DictReader(schedule_file)
        ]


def in_window(time_ns, windows):
    return any(start <= time_ns < end for start, end in windows)


def read_throughput_mbps(data_dir):
    path = Path(data_dir) / "tcp_flow_0_progress.csv"
    last_bytes = 0
    with path.open(newline="", encoding="utf-8") as progress_file:
        for row in csv.reader(progress_file):
            if len(row) >= 3:
                last_bytes = float(row[2])
    return last_bytes * 8.0 / (simulation_end_time_ns / 1e9) / 1e6


def summarize_console(path, windows):
    summary = {
        "ml_decisions": 0,
        "ml_ready": 0,
        "assists": 0,
        "assists_in_window": 0,
        "assists_outside": 0,
        "decisions_outside": 0,
        "path_resets": 0,
        "retracted_losses": 0,
    }
    outside_assist_times = []
    for line in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        if "HarpV7Estimator" in line and "event=PATH_RESET" in line:
            summary["path_resets"] += 1
            continue
        if "HarpV7LossHistory" in line and "event=LATE_SIGNAL_RETRACT" in line:
            summary["retracted_losses"] += 1
            continue
        if "HarpV7MlDecision" not in line:
            continue
        time_match = TIME_PATTERN.search(line)
        if not time_match:
            raise ValueError("HarpV7MlDecision without a time prefix: " + line)
        time_ns = int(round(float(time_match.group(1)) * 1e9))
        fields = dict(FIELD_PATTERN.findall(line))
        inside = in_window(time_ns, windows)

        summary["ml_decisions"] += 1
        summary["ml_ready"] += fields.get("control_ready") == "1"
        summary["decisions_outside"] += not inside
        if fields.get("assisted") == "1":
            summary["assists"] += 1
            if inside:
                summary["assists_in_window"] += 1
            else:
                summary["assists_outside"] += 1
                outside_assist_times.append(time_ns / 1e9)
    return summary, outside_assist_times


def main():
    windows = read_windows(test_dir / "templates/template_gsl_random_loss_schedule.csv")
    rows = []
    outside_times = {}
    for run in get_tcp_run_list():
        row = {
            "variant": run["variant"],
            "label": variant_labels[run["variant"]],
            "throughput_mbps": "%.3f" % read_throughput_mbps(
                test_dir / "temp/data" / run["name"]
            ),
        }
        if run["tcp_socket_type"] == "TcpHarpCubicV7":
            summary, times = summarize_console(
                test_dir / "temp/runs" / run["name"] / "logs_ns3/console.txt", windows
            )
            row.update(summary)
            outside_times[run["variant"]] = times
        rows.append(row)

    fields = [
        "variant",
        "label",
        "throughput_mbps",
        "ml_decisions",
        "ml_ready",
        "assists",
        "assists_in_window",
        "assists_outside",
        "decisions_outside",
        "path_resets",
        "retracted_losses",
    ]
    output = test_dir / "temp/pdf/comparison/v7_ab_summary.csv"
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("w", newline="", encoding="utf-8") as summary_file:
        writer = csv.DictWriter(summary_file, fieldnames=fields, restval="")
        writer.writeheader()
        writer.writerows(rows)

    writer = csv.DictWriter(sys.stdout, fieldnames=fields, restval="")
    writer.writeheader()
    writer.writerows(rows)
    for variant, times in outside_times.items():
        shown = ", ".join("%.3f" % t for t in times[:20])
        more = " ..." if len(times) > 20 else ""
        print(f"{variant} assists outside GSL loss windows (s): {shown or '-'}{more}")
    print("Wrote " + str(output))


if __name__ == "__main__":
    main()
