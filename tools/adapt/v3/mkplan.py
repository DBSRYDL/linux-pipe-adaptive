#!/usr/bin/env python3
"""Write v3 guest plans. usage: mkplan.py OUTDIR"""
import sys, os
out = sys.argv[1]
os.makedirs(out, exist_ok=True)

def adaptive(minslots, idle_ms, grow=3):
    return [
        "sysctl pipe-adaptive 0",
        "sysctl pipe-adaptive-max-slots 256",
        f"sysctl pipe-adaptive-min-slots {minslots}",
        "sysctl pipe-adaptive-window-ms 100",
        "sysctl pipe-adaptive-params 0 0 0 0",
        f"sysctl pipe-adaptive-grow {grow}",
        "sysctl pipe-adaptive-shrink 1",
        "sysctl pipe-adaptive-debug 0",
        f"sysctl pipe-adaptive-idle-ms {idle_ms}",
        "sysctl pipe-adaptive 1",
    ]

CELLS = {
    # name: (kernel, sysctl lines)
    "U64": ("orig", []),
    "LEG16": ("legacy", adaptive(16, 0)),
    "LEG2": ("legacy", adaptive(2, 0)),
    "NEW": ("new", adaptive(2, 1000)),
    "NEWnoidle": ("new", adaptive(2, 0)),
    "NEW16": ("new", adaptive(16, 1000)),
}

def suite(label, reps_scale=1, extra_nobudget=False):
    L = []
    R = lambda n: max(1, n * reps_scale)
    for r in range(1, R(5) + 1):
        L.append(f"run w9 --idle 500 --low 500 --busy 2 --dur 15 --low-ms 50 --headroom 64 --label {label} --rep {r}")
        L.append(f"run w10 --idle-s 3 --burst-s 3 --label {label} --rep {r}")
    if extra_nobudget:
        for r in range(1, R(2) + 1):
            L.append(f"run w9 --idle 500 --low 500 --busy 2 --dur 15 --low-ms 50 --budget 0 --label {label}-nobudget --rep {r}")
    for r in range(1, R(3) + 1):
        L.append(f"run w9 --idle 450 --low 450 --busy 100 --dur 15 --low-ms 50 --headroom 256 --label {label}-W9b --rep {r}")
        L.append(f"run w7 --dur 10 --period-ms 50 --msg 256 --label {label} --rep {r}")
        for m in ("hl", "hh", "ll", "lh"):
            L.append(f"run w11 --mode {m} --dur 5 --label {label} --rep {r}")
        for msg in (64, 512):
            L.append(f"run small --msg {msg} --dur 3 --label {label} --rep {r}")
    for r in range(1, R(2) + 1):
        for c in ("unused", "stop64", "stopgrown", "lowfreq", "blkreader", "blkwriter", "data"):
            L.append(f"run w8 --case {c} --dur 9 --label {label} --rep {r}")
        for m in ("churn", "uid", "resize"):
            L.append(f"run w12 --mode {m} --dur 5 --label {label} --rep {r}")
    return L

for name, (kern, cfg) in CELLS.items():
    lines = [f"# cell {name} kernel {kern}"] + cfg + suite(name, extra_nobudget=(name == "NEW"))
    open(os.path.join(out, f"syn-{name}.plan"), "w").write("\n".join(lines) + "\n")
    # replicate (independent boot) plan, fewer reps: W9 + W10 only
    rl = [f"# replicate {name}"] + cfg
    for r in range(1, 4):
        rl.append(f"run w9 --idle 500 --low 500 --busy 2 --dur 15 --low-ms 50 --headroom 64 --label {name} --rep {r}")
        rl.append(f"run w10 --idle-s 3 --burst-s 3 --label {name} --rep {r}")
    open(os.path.join(out, f"rep-{name}.plan"), "w").write("\n".join(rl) + "\n")

# safety plan for the debug (KASAN, lockdep) kernel: aggressive worker
for idle in (100, 10):
    s = [f"# safety idle_ms={idle}"] + adaptive(2, idle)
    for m in ("churn", "uid", "resize"):
        s.append(f"run w12 --mode {m} --dur 8 --label SAFE{idle} --rep 1")
    for c in ("unused", "stop64", "stopgrown", "lowfreq", "blkreader", "blkwriter", "data"):
        s.append(f"run w8 --case {c} --dur 3 --label SAFE{idle} --rep 1")
    s.append(f"run w9 --idle 200 --low 200 --busy 2 --dur 6 --low-ms 20 --headroom 64 --label SAFE{idle} --rep 1")
    s.append(f"run w10 --idle-s 1 --burst-s 2 --label SAFE{idle} --rep 1")
    s.append(f"run w11 --mode hl --dur 2 --label SAFE{idle} --rep 1")
    # toggle adaptive while pipes are live
    s.append("sysctl pipe-adaptive 0")
    s.append(f"run w12 --mode churn --dur 3 --label SAFE{idle}-off --rep 1")
    s.append("sysctl pipe-adaptive 1")
    s.append(f"run w12 --mode resize --dur 3 --label SAFE{idle}-on2 --rep 1")
    open(os.path.join(out, f"safety-{idle}.plan"), "w").write("\n".join(s) + "\n")
print("plans written to", out)
