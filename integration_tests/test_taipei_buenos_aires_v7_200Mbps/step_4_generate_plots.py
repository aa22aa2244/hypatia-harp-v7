"""從四組 ns-3 log 產生 CSV、單組圖、比較圖與 V7 A/B 決策摘要。"""

import exputil

from run_list import get_tcp_run_list, variant_labels

local_shell = exputil.LocalShell()
local_shell.remove_force_recursive("temp/pdf")
local_shell.remove_force_recursive("temp/data")
local_shell.make_full_dir("temp/pdf")
local_shell.make_full_dir("temp/data")

runs = get_tcp_run_list()
for run in runs:
    local_shell.make_full_dir("temp/pdf/" + run["name"])
    local_shell.make_full_dir("temp/data/" + run["name"])
    local_shell.perfect_exec(
        "cd ../../ns3-sat-sim/simulator/contrib/basic-sim/tools/plotting/plot_tcp_flow; "
        "python plot_tcp_flow.py "
        "../../../../../../../integration_tests/test_taipei_buenos_aires_v7_200Mbps/"
        "temp/runs/" + run["name"] + "/logs_ns3 "
        "../../../../../../../integration_tests/test_taipei_buenos_aires_v7_200Mbps/"
        "temp/data/" + run["name"] + " "
        "../../../../../../../integration_tests/test_taipei_buenos_aires_v7_200Mbps/"
        "temp/pdf/" + run["name"] + " 0 " + str(100 * 1000 * 1000),
        output_redirect=exputil.OutputRedirect.CONSOLE,
    )

local_shell.make_full_dir("temp/pdf/comparison")
local_shell.perfect_exec(
    "python3 plot_harp_comparison.py temp/pdf/comparison "
    + " ".join(
        "temp/data/" + run["name"] + "=" + "'" + variant_labels[run["variant"]] + "'"
        for run in runs
    ),
    output_redirect=exputil.OutputRedirect.CONSOLE,
)
local_shell.perfect_exec(
    "python3 compare_v7_ab.py",
    output_redirect=exputil.OutputRedirect.CONSOLE,
)
