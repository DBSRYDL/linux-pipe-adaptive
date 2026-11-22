#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Common team runner: x86_64 config-test, busybox initramfs, off/on smoke tests.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
MODE=production
BUILD=1
BUILD_ONLY=0
CONFIG=$ROOT/tools/adapt/config-test
while [ "$#" -gt 0 ]; do
    case "$1" in
        --selftest) MODE=selftest ;;
        --no-build) BUILD=0 ;;
        --build-only) BUILD_ONLY=1 ;;
        --config) shift; CONFIG=$1 ;;
        *) echo "usage: $0 [--selftest] [--no-build]" \
                "[--build-only] [--config path]"; exit 2 ;;
    esac
    shift
done
B=${ADAPT_BUILD:-$ROOT/.adapt-build/common-$MODE}
mkdir -p "$B" "$ROOT/tools/adapt/logs"
B=$(cd "$B" && pwd)
CONFIG=$(realpath "$CONFIG")
FLAGS=
[ "$MODE" = selftest ] && FLAGS=-DPIPE_ADAPT_SELFTEST
if [ "$BUILD" = 1 ]; then
    cp "$CONFIG" "$B/.config"
    make -s -C "$ROOT" O="$B" olddefconfig
    # Reject accidentally benchmarking a debug build, or weakening test config.
    for name in PROVE_LOCKING KASAN DEBUG_ATOMIC_SLEEP; do
        if grep -qx "CONFIG_$name=y" "$CONFIG"; then
            grep -qx "CONFIG_$name=y" "$B/.config"
        else
            ! grep -qx "CONFIG_$name=y" "$B/.config"
        fi
    done
    grep -qx CONFIG_DEBUG_FS=y "$B/.config"
    make -s -C "$ROOT" O="$B" -j"${ADAPT_JOBS:-$(nproc)}" \
        KCFLAGS="$FLAGS" bzImage
    printf '%s\n' "$MODE" > "$B/test-mode"
fi
test -s "$B/arch/x86/boot/bzImage"
test "$(cat "$B/test-mode")" = "$MODE"
if [ "$BUILD_ONLY" = 1 ]; then
    echo "RESULT: PASS (build only; $MODE; $CONFIG)"
    exit 0
fi
# Merge verification always uses the debug configuration, never config-perf.
for name in PROVE_LOCKING KASAN DEBUG_ATOMIC_SLEEP DEBUG_FS; do
    grep -qx "CONFIG_$name=y" "$B/.config" || {
        echo "RESULT: FAIL (merge test requires CONFIG_$name=y)"; exit 1;
    }
done
IR=$(mktemp -d "$B/initramfs.XXXXXX")
mkdir -p "$IR/bin" "$IR/dev" "$IR/proc" "$IR/sys"
cp "${ADAPT_BUSYBOX:-$(command -v busybox)}" "$IR/bin/busybox"
cp "$ROOT/tools/adapt/initramfs/init" "$IR/init"
chmod +x "$IR/init" "$IR/bin/busybox"
for name in pipe_common_smoke pipe_constraint; do
    gcc -O2 -Wall -Wextra -Werror -static -o "$IR/bin/$name" \
        "$ROOT/tools/adapt/tests/$name.c"
done
(cd "$IR" && find . | cpio -o -H newc -R 0:0 --quiet | \
    gzip > "$B/initramfs.cpio.gz")
ACCEL=()
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    ACCEL=(-enable-kvm -cpu host)
fi
SELFTEST=0
[ "$MODE" = selftest ] && SELFTEST=1
LOG=$ROOT/tools/adapt/logs/qemu-$MODE-$(date -u +%Y%m%dT%H%M%SZ)-$$.log
set +e
timeout "${ADAPT_TIMEOUT:-300}" qemu-system-x86_64 "${ACCEL[@]}" \
    -kernel "$B/arch/x86/boot/bzImage" -initrd "$B/initramfs.cpio.gz" \
    -append "console=ttyS0 panic=-1 oops=panic adapt.selftest=$SELFTEST" \
    -m 1G -smp 4 -no-reboot -display none -monitor none -serial stdio \
    > "$LOG" 2>&1
STATUS=$?
set -e
cp "$LOG" "$B/qemu.log"
grep -aE '^(ADAPT_TEST|CONSTRAINT_TEST|not ok |# [0-9]+ tests)' "$LOG" || true
test "$STATUS" = 0 || { echo "RESULT: FAIL (QEMU exit $STATUS; $LOG)"; exit 1; }
ARGS=()
[ "$MODE" = selftest ] && ARGS=(--selftest)
python3 "$ROOT/tools/adapt/validate_qemu_log.py" "$LOG" "${ARGS[@]}"
echo "Log: $LOG"
