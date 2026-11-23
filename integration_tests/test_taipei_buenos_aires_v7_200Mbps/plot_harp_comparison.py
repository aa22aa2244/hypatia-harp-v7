"""把 CUBIC、HARP 6.0、HARP 7.0 與 HARP 7.0 + A/B 疊在同一張圖。"""

import os
import subprocess
import sys

PLOTS = [
    (
        "tcp_flow_0_cwnd.csv",
        "comparison_cwnd.pdf",
        "Congestion window (segments)",
        "($3 / 1380.0)",
    ),
    (
        "tcp_flow_0_progress.csv",
        "comparison_progress.pdf",
        "Progress (Mbit)",
        "($3 * 8.0 / 1000000.0)",
    ),
    ("tcp_flow_0_rate_in_intervals.csv", "comparison_rate.pdf", "Rate (Mbit/s)", "($3)"),
    ("tcp_flow_0_rtt.csv", "comparison_rtt.pdf", "RTT (ms)", "($3 / 1000000.0)"),
]


def quote(value):
    return value.replace("\\", "\\\\").replace("'", "\\'")


COLORS = ("#1f77b4", "#d62728", "#9467bd", "#2ca02c", "#ff7f0e")


def generate_plot(data_files, labels, output_file, ylabel, expression):
    plots = []
    for data_dir, color, label in zip(data_files, COLORS, labels):
        plots.append(
            "'%s' using ($2 / 1000000000.0):%s with lines linewidth 1.5 "
            "linecolor rgb '%s' title '%s'"
            % (quote(data_dir), expression, color, label)
        )

    script = "\n".join(
        [
            "set terminal pdfcairo enhanced color size 10,5.5",
            "set output '%s'" % quote(output_file),
            "set title 'TCP CUBIC vs HARP-Cubic 6.0 / 7.0 / 7.0 + A/B (ISL 200 Mbps, GSL loss 0.5%)'",
            "set xlabel 'Simulation time (s)'",
            "set ylabel '%s'" % ylabel,
            "set datafile separator ','",
            "set grid",
            "set key outside top center horizontal",
            "plot " + ", ".join(plots),
        ]
    )
    subprocess.run(["gnuplot"], input=script, text=True, check=True)


def main():
    if not 3 <= len(sys.argv) <= 2 + len(COLORS):
        raise SystemExit(
            "Usage: plot_harp_comparison.py OUTPUT_DIR DATA_DIR=LABEL [DATA_DIR=LABEL ...]"
        )

    output_dir = sys.argv[1]
    input_dirs = []
    labels = []
    for item in sys.argv[2:]:
        path, separator, label = item.partition("=")
        if not separator or not label:
            raise SystemExit("Each input must be DATA_DIR=LABEL: " + item)
        input_dirs.append(path)
        labels.append(label)
    os.makedirs(output_dir, exist_ok=True)
    for filename, output_name, ylabel, expression in PLOTS:
        generate_plot(
            [os.path.join(path, filename) for path in input_dirs],
            labels,
            os.path.join(output_dir, output_name),
            ylabel,
            expression,
        )


if __name__ == "__main__":
    main()
