#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# [5] benchmark runner (#14): config-perf kernel, KVM guest, one CSV per boot.
#
#   run_bench.sh baseline                      fixed 64 KiB and 1 MiB, W1-W6
#   run_bench.sh pair --grow 2 --shrink 1      one adaptive pair
#   run_bench.sh pair --grow 3 --min-slots 16 --max-slots 16
#                                              decisions run, sizes cannot move
#   run_bench.sh policy                        all 15 pairs, one boot each
#   run_bench.sh smoke --allow-tcg             tiny functional check
#
# Options of this script (everything else goes to plan.py, e.g. --only W1,W5
# --reps 5 --pins diff):
#   --src DIR        kernel source to build, default this tree. A vanilla
#                    worktree works: the tools always come from this tree.
#   --no-build       reuse the kernel in the build directory
#   --allow-tcg      run without KVM. The CSV is marked and is not a result.
#   --host-cpus L    pin QEMU with taskset -c L
#   --tag NAME       a repeat in another boot: the file gets -NAME and is
#                    only compared with files of the same tag
#
# Environment: ADAPT_BUILD, ADAPT_JOBS, ADAPT_BUSYBOX as in run_qemu_test.sh;
# BENCH_TIMEOUT (seconds, default 6 h), BENCH_MEM (default 4G).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
BENCH=$ROOT/tools/adapt/bench
[ "$#" -ge 1 ] || { sed -n '3,20p' "$0"; exit 2; }
PRESET=$1
shift
SRC=$ROOT
BUILD=1
TCG=0
HOST_CPUS=
TAG=
PLAN_ARGS=()
while [ "$#" -gt 0 ]; do
    case "$1" in
        --src) shift; SRC=$(cd "$1" && pwd) ;;
        --no-build) BUILD=0 ;;
        --allow-tcg) TCG=1 ;;
        --host-cpus) shift; HOST_CPUS=$1 ;;
        --tag) shift; TAG=$1 ;;
        *) PLAN_ARGS+=("$1") ;;
    esac
    shift
done

if [ "$PRESET" = policy ]; then
    # A fresh guest per pair: no state carries from one policy to the next.
    ARGS=(--src "$SRC")
    [ "$TCG" = 1 ] && ARGS+=(--allow-tcg)
    [ -n "$HOST_CPUS" ] && ARGS+=(--host-cpus "$HOST_CPUS")
    [ -n "$TAG" ] && ARGS+=(--tag "$TAG")
    for grow in 1 2 3 4 5; do
        for shrink in 1 2 3; do
            [ "$grow$shrink" = 11 ] && [ "$BUILD" = 1 ] || ARGS+=(--no-build)
            bash "$0" pair --grow "$grow" --shrink "$shrink" "${ARGS[@]}" \
                "${PLAN_ARGS[@]}"
        done
    done
    exit 0
fi

case "$TAG" in *[!A-Za-z0-9_]*) echo "--tag takes letters, digits and _"
                                exit 2 ;; esac
COMMIT=$(git -C "$SRC" rev-parse --short=9 HEAD)
# Last commit that changed kernel code: tool-only commits reuse the build.
KSRC=$(git -C "$SRC" log -1 --format=%h --abbrev=9 -- . ':(exclude)tools' \
       ':(exclude)README.md' ':(exclude).gitignore')
if ! git -C "$SRC" diff --quiet HEAD -- . ':(exclude)tools'; then
    COMMIT=$COMMIT-dirty
    KSRC=$KSRC-dirty
fi
[ -f "$SRC/fs/pipe_adapt.c" ] || PLAN_ARGS+=(--no-adaptive)
PLAN_ARGS=("$PRESET" "${PLAN_ARGS[@]}")
B=${ADAPT_BUILD:-$ROOT/.adapt-build/bench-$KSRC}
mkdir -p "$B" "$ROOT/tools/adapt/logs" "$BENCH/results"
B=$(cd "$B" && pwd)
python3 "$BENCH/plan.py" "${PLAN_ARGS[@]}" > "$B/plan"
ROWS=$(python3 "$BENCH/plan.py" "${PLAN_ARGS[@]}" --rows)

CONFIG=$ROOT/tools/adapt/config-perf
if [ "$BUILD" = 1 ]; then
    cp "$CONFIG" "$B/.config"
    make -s -C "$SRC" O="$B" olddefconfig
    bash "$ROOT/tools/adapt/check_config.sh" perf "$B/.config"
    make -s -C "$SRC" O="$B" -j"${ADAPT_JOBS:-$(nproc)}" bzImage
    printf '%s\n' "$KSRC" > "$B/bench-commit"
fi
if [ ! -s "$B/arch/x86/boot/bzImage" ] ||
   [ "$(cat "$B/bench-commit" 2>/dev/null)" != "$KSRC" ]; then
    echo "BENCH_RESULT: FAIL ($B has no kernel built from $KSRC;" \
         "run without --no-build)"
    exit 1
fi
bash "$ROOT/tools/adapt/check_config.sh" perf "$B/.config"

IR=$(mktemp -d "$B/initramfs.XXXXXX")
mkdir -p "$IR/bin" "$IR/dev" "$IR/proc" "$IR/sys" "$IR/tmp"
cp "${ADAPT_BUSYBOX:-$(command -v busybox)}" "$IR/bin/busybox"
cp "$BENCH/init" "$IR/init"
cp "$B/plan" "$IR/plan"
gcc -O2 -Wall -Wextra -Werror -static -o "$IR/bin/pipebench" \
    "$BENCH/pipebench.c"
chmod +x "$IR/init" "$IR/bin/busybox"
(cd "$IR" && find . | cpio -o -H newc -R 0:0 --quiet | \
    gzip > "$B/bench-initramfs.cpio.gz")

ACCEL=tcg
QEMU=(qemu-system-x86_64)
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    ACCEL=kvm
    QEMU+=(-enable-kvm -cpu host)
elif [ "$TCG" != 1 ]; then
    echo "BENCH_RESULT: FAIL (/dev/kvm is not usable; --allow-tcg only" \
         "checks that the tools run)"
    exit 1
fi
[ -n "$HOST_CPUS" ] && QEMU=(taskset -c "$HOST_CPUS" "${QEMU[@]}")
GOV=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null \
      || echo unknown)
TURBO=unknown
if [ -r /sys/devices/system/cpu/intel_pstate/no_turbo ]; then
    TURBO=$([ "$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)" = 1 ] \
            && echo off || echo on)
elif [ -r /sys/devices/system/cpu/cpufreq/boost ]; then
    TURBO=$([ "$(cat /sys/devices/system/cpu/cpufreq/boost)" = 0 ] \
            && echo off || echo on)
fi
if [ "$ACCEL" = kvm ]; then
    [ "$GOV" = performance ] || echo "note: CPU governor is $GOV" \
        "(handoff 5 asks for performance)"
    [ "$TURBO" != on ] || echo "note: turbo is on (handoff 5 asks for off)"
fi

STAMP=$(date -u +%Y%m%dT%H%M%SZ)
# The planner resolves defaults and option order: pair --grow 2 is G2-S1.
NAME=$(python3 "$BENCH/plan.py" "${PLAN_ARGS[@]}" --name)
LOG=$ROOT/tools/adapt/logs/bench-$NAME-$COMMIT-$STAMP.log
OUT=$BENCH/results/$NAME-$COMMIT${TAG:+-$TAG}
[ "$ACCEL" = kvm ] || OUT=$OUT-tcg
OUT=$OUT.csv
# "cpu:core" of every host CPU. On a hybrid CPU the P-cores have two CPUs
# per core and the higher maximum frequency (#23 B-5).
CORES=$(lscpu -e=CPU,CORE 2>/dev/null |
        awk 'NR > 1 { printf "%s%s:%s", s, $1, $2; s = " " }')
MAXMHZ=$(lscpu -e=CPU,MAXMHZ 2>/dev/null |
         awk 'NR > 1 { printf "%s%s:%s", s, $1, ($2 + 0 > 0 ? int($2) : "-")
                       s = " " }')
echo "BENCH: $NAME, kernel $COMMIT, $ACCEL, $ROWS rows expected"
set +e
# stdin from /dev/null: timeout puts QEMU in a background process group, and
# "-serial stdio" on a terminal would then stop it (SIGTTOU) before it boots.
timeout "${BENCH_TIMEOUT:-21600}" "${QEMU[@]}" \
    -kernel "$B/arch/x86/boot/bzImage" -initrd "$B/bench-initramfs.cpio.gz" \
    -append "console=ttyS0 panic=-1 oops=panic" \
    -m "${BENCH_MEM:-4G}" -smp 4,sockets=4,cores=1,threads=1 -no-reboot \
    -display none -monitor none -serial stdio < /dev/null > "$LOG" 2>&1
STATUS=$?
set -e
test "$STATUS" = 0 || { echo "BENCH_RESULT: FAIL (QEMU exit $STATUS; $LOG)";
                        exit 1; }
META=(--meta "kernel_commit=$COMMIT" --meta "kernel_source_commit=$KSRC"
      --meta "accel=$ACCEL"
      --meta "config=config-perf $(sha256sum "$CONFIG" | cut -c1-12)"
      --meta "plan=${PLAN_ARGS[*]}" --meta "date_utc=$STAMP"
      --meta "workloads=$(python3 "$BENCH/plan.py" smoke --workloads)"
      --meta "host_cpu=$(sed -n 's/^model name[^:]*: *//p' /proc/cpuinfo |
                         head -n 1)"
      --meta "host_threads=$(nproc)" --meta "host_governor=$GOV"
      --meta "host_turbo=$TURBO" --meta "host_cpus=${HOST_CPUS:-unpinned}"
      --meta "host_cpu_core=${CORES:-unknown}"
      --meta "host_cpu_maxmhz=${MAXMHZ:-unknown}"
      --meta "qemu=$(qemu-system-x86_64 --version | head -n 1)"
      --meta "guest=${BENCH_MEM:-4G} smp 4,sockets=4,cores=1,threads=1")
# what the adaptive config ran with, also where it is the default: grow,
# shrink, min_slots, max_slots, window_ms, params
while IFS= read -r setting; do
    [ -z "$setting" ] || META+=(--meta "$setting")
done < <(python3 "$BENCH/plan.py" "${PLAN_ARGS[@]}" --meta)
[ -z "$TAG" ] || META+=(--meta "tag=$TAG")
[ "$ACCEL" = kvm ] || META+=(--meta "WARNING=tcg run, not a measurement")
python3 "$BENCH/analyze.py" extract "$LOG" --out "$OUT" --rows "$ROWS" \
    "${META[@]}"
echo "Log: $LOG"
python3 "$BENCH/analyze.py" summary "$OUT"
