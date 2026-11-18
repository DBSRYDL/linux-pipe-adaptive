#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run pipebench over workloads and capacity modes, print median results.

    gcc -O2 -o pipebench pipebench.c
    ./run.py                          # fixed 64K and 1M on workloads A-D
    ./run.py --adaptive               # also the adaptive mode (pipe size not set)
    ./run.py -w A B --sizes 16K 64K 256K 1M --reps 3
    ./run.py --quick                  # 1/8 of the data, to check that it works

Modes
  fixed N   : pipebench -s N   (F_SETPIPE_SZ; such a pipe is not adapted)
  adaptive  : pipebench -s 0   (size left alone). If the on/off sysctl exists
              (--sysctl, default /proc/sys/fs/pipe-adaptive) it is set to 1 for
              this mode and to 0 for the fixed modes; that needs root.
"""
import argparse
import csv
import os
import statistics
import subprocess
import sys

COLS = ["cap_start", "elapsed_ms", "mibps", "blocked_ms", "blocked_ratio", "blocks",
        "full_ratio", "avg_occ", "avg_cap", "cap_min", "cap_max", "cap_changes",
        "w_vcsw", "w_ivcsw", "r_vcsw", "r_ivcsw"]

# name: (description, data MiB per phase, producer work us per phase, consumer options)
WORKLOADS = {
    "A": ("burst: consumer runs 30 ms / pauses 15 ms, producer ~37 MiB/s",
          [128], [100], ["-r", "30", "-p", "15"]),
    "B": ("bottleneck: consumer always slower (~19 MiB/s vs ~37 MiB/s)",
          [64], [100], ["-c", "200"]),
    "C": ("phase change: low (2 MiB/s) -> high (37 MiB/s) -> low, consumer 30/15 ms",
          [6, 192, 12], [2000, 100, 2000], ["-r", "30", "-p", "15"]),
    "D": ("rare burst: consumer pauses 15 ms once every 3 s, producer ~37 MiB/s",
          [1024], [100], ["-r", "2985", "-p", "15"]),
}


def parse_size(s):
    s = s.upper()
    mult = {"K": 1024, "M": 1 << 20}.get(s[-1], 1)
    return int(s[:-1]) * mult if s[-1] in "KM" else int(s)


def human(n):
    n = int(n)
    return f"{n >> 20}M" if n >= 1 << 20 and n % (1 << 20) == 0 else f"{n // 1024}K"


def set_sysctl(path, val):
    try:
        with open(path, "w") as f:
            f.write(val)
        return True
    except OSError:
        return False


def run_once(bench, size, mib, work, cons):
    cmd = [bench, "-s", str(size), "-m", ",".join(map(str, mib)),
           "-w", ",".join(map(str, work))] + cons
    out = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout.strip()
    return dict(zip(COLS, [float(x) for x in out.split(",")]))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("-w", "--workloads", nargs="+", default=list(WORKLOADS), choices=list(WORKLOADS))
    ap.add_argument("--sizes", nargs="+", default=["64K", "1M"], help="fixed capacities")
    ap.add_argument("--adaptive", action="store_true", help="also run with the size not set")
    ap.add_argument("--sysctl", default="/proc/sys/fs/pipe-adaptive")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--quick", action="store_true", help="1/8 of the data")
    ap.add_argument("--bench", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "pipebench"))
    ap.add_argument("--csv", default="bench_results.csv")
    args = ap.parse_args()

    if not os.access(args.bench, os.X_OK):
        sys.exit(f"{args.bench} not found: build it with  gcc -O2 -o pipebench pipebench.c")

    have_sysctl = os.path.exists(args.sysctl)
    modes = [(f"fixed {human(parse_size(s))}", parse_size(s)) for s in args.sizes]
    if args.adaptive:
        modes.append(("adaptive" if have_sysctl else "size unset", 0))
        if not have_sysctl:
            print(f"note: {args.sysctl} does not exist; 'size unset' is the kernel default behaviour")

    rows = []
    for key in args.workloads:
        desc, mib, work, cons = WORKLOADS[key]
        if args.quick:
            mib = [max(1, m // 8) for m in mib]
        medians = []
        for name, size in modes:
            if have_sysctl and not set_sysctl(args.sysctl, "1" if size == 0 else "0"):
                sys.exit(f"cannot write {args.sysctl}: run as root")
            runs = []
            for rep in range(args.reps):
                r = run_once(args.bench, size, mib, work, cons)
                runs.append(r)
                rows.append({"workload": key, "mode": name, "rep": rep, **r})
            runs.sort(key=lambda r: r["elapsed_ms"])
            med = runs[len(runs) // 2]                     # median run by elapsed time
            spread = (runs[-1]["elapsed_ms"] - runs[0]["elapsed_ms"]) / med["elapsed_ms"]
            medians.append((name, med, spread))
        if have_sysctl:
            set_sysctl(args.sysctl, "0")

        best = min(m["elapsed_ms"] for _, m, _ in medians)
        base = next((m["elapsed_ms"] for n, m, _ in medians if n == "fixed 64K"), None)
        print(f"\n[{key}] {desc}  ({sum(mib)} MiB, median of {args.reps})")
        print(f"{'mode':<11} {'elapsed_ms':>10} {'vs 64K':>8} {'NP':>6} {'spread':>7} {'blocked':>8} "
              f"{'full':>6} {'avg cap':>8} {'changes':>7} {'w_vcsw':>7}")
        for name, m, spread in medians:
            vs = f"{(base / m['elapsed_ms'] - 1) * 100:+.1f}%" if base else "-"
            print(f"{name:<11} {m['elapsed_ms']:>10.1f} {vs:>8} {best / m['elapsed_ms']:>6.3f} "
                  f"{spread * 100:>6.1f}% {m['blocked_ratio'] * 100:>7.1f}% {m['full_ratio'] * 100:>5.1f}% "
                  f"{m['avg_cap'] / 1024:>7.0f}K {int(m['cap_changes']):>7} {int(m['w_vcsw']):>7}")

    with open(args.csv, "w", newline="") as f:
        wr = csv.DictWriter(f, fieldnames=["workload", "mode", "rep"] + COLS)
        wr.writeheader()
        wr.writerows(rows)
    print(f"\nsaved: {args.csv}")


if __name__ == "__main__":
    main()
