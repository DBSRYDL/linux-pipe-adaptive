#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Build a small test kernel, boot it in QEMU with the pipe tests as init, and
# report PASS or FAIL. Run it from anywhere inside the source tree:
#
#     tools/adapt/run_qemu_test.sh            # build + boot + verdict
#     tools/adapt/run_qemu_test.sh --no-build # reuse the last kernel build
#
# Environment:
#     ADAPT_BUILD    build directory            (default: <tree>/.adapt-build)
#     ADAPT_TIMEOUT  seconds before QEMU is killed (default: 900)
#     ADAPT_JOBS     make -j value               (default: number of CPUs)
#
# Exit code 0 = PASS. The full console log is kept in $ADAPT_BUILD/qemu.log.
# Needs: gcc (with static libc), make, flex, bison, bc, libelf, cpio, gzip,
#        qemu-system-x86_64. KVM is used when /dev/kvm is usable.
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
B=${ADAPT_BUILD:-$ROOT/.adapt-build}
JOBS=${ADAPT_JOBS:-$(nproc)}
TIMEOUT=${ADAPT_TIMEOUT:-900}
FRAG=$ROOT/tools/adapt/qemu/adapt.config
LOG=$B/qemu.log
BUILD=1
[ "${1:-}" = "--no-build" ] && BUILD=0

# The test ioctl exists only on branches that carry pipe_resize_locked().
SELFTEST=0
grep -q PIPE_ADAPT_SELFTEST "$ROOT/fs/pipe.c" && SELFTEST=1

mkdir -p "$B"

if [ $BUILD = 1 ]; then
	echo "== config (tinyconfig + $FRAG)"
	if [ ! -f "$B/.config" ] || [ "$FRAG" -nt "$B/.config" ]; then
		make -s -C "$ROOT" O="$B" tinyconfig
		"$ROOT/scripts/kconfig/merge_config.sh" -m -O "$B" "$B/.config" "$FRAG" > /dev/null
		make -s -C "$ROOT" O="$B" olddefconfig
	fi
	missing=0
	for opt in $(grep -o '^CONFIG_[A-Z0-9_]*=y' "$FRAG"); do
		grep -q "^$opt\$" "$B/.config" || { echo "config option did not stick: $opt"; missing=1; }
	done
	[ $missing = 0 ] || { echo "RESULT: FAIL (config)"; exit 1; }

	echo "== build kernel (-j$JOBS, selftest hook: $SELFTEST)"
	make -s -C "$ROOT" O="$B" -j"$JOBS" KCFLAGS=-DPIPE_ADAPT_SELFTEST bzImage
fi

KERNEL=$B/arch/x86/boot/bzImage
[ -f "$KERNEL" ] || { echo "no kernel at $KERNEL (run without --no-build)"; exit 1; }

echo "== build initramfs"
IR=$B/adapt-initramfs
rm -rf "$IR"
mkdir -p "$IR/bin"
gcc -O2 -Wall -static -o "$IR/init" "$ROOT/tools/adapt/qemu/init.c"
gcc -O2 -Wall -static -o "$IR/bin/pipe_smoke" "$ROOT/tools/adapt/tests/pipe_smoke.c"
gcc -O2 -Wall -static -o "$IR/bin/pipebench" "$ROOT/tools/adapt/bench/pipebench.c"
(cd "$IR" && find . | cpio -o -H newc -R 0:0 --quiet | gzip > "$B/adapt-initramfs.cpio.gz")

ACCEL=""
[ -w /dev/kvm ] && ACCEL="-enable-kvm -cpu host"

echo "== boot in QEMU (${ACCEL:-no KVM: software emulation, slow}), log: $LOG"
set +e
# shellcheck disable=SC2086
timeout "$TIMEOUT" qemu-system-x86_64 $ACCEL \
	-kernel "$KERNEL" -initrd "$B/adapt-initramfs.cpio.gz" \
	-append "console=ttyS0 earlyprintk=serial,ttyS0 panic=-1 oops=panic adapt.require_selftest=$SELFTEST" \
	-m 1G -smp 2 -no-reboot -display none -monitor none -serial stdio \
	< /dev/null 2>&1 | tee "$LOG" | grep -a -E '^(ok|not ok|#|ADAPT_TEST_RESULT)' 
set -e

BAD='BUG:|WARNING:|KASAN:|INFO: possible|INFO: trying to register|Kernel panic|general protection fault|Oops:|invalid opcode|DEBUG_LOCKS_WARN_ON|sleeping function called from invalid context'
echo
if grep -a -E -q "$BAD" "$LOG"; then
	echo "kernel complaints found in the log:"
	grep -a -E -n "$BAD" "$LOG" | head -20
	echo "RESULT: FAIL (kernel warnings, see $LOG)"
	exit 1
fi
if grep -a -q '^ADAPT_TEST_RESULT: PASS' "$LOG"; then
	echo "RESULT: PASS"
	exit 0
fi
echo "RESULT: FAIL (tests failed or the VM did not finish, see $LOG)"
exit 1
