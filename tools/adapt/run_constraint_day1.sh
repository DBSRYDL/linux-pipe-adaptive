#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Build and boot an isolated test kernel; never installs the kernel on the host.
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
MODE=${1:-selftest}
case "$MODE" in
	selftest) FLAGS=-DPIPE_ADAPT_SELFTEST; INIT_ARGS= ;;
	production) FLAGS=; INIT_ARGS='-- --expect-no-selftest' ;;
	*) echo "usage: $0 [selftest|production]" >&2; exit 2 ;;
esac
B=${CONSTRAINT_BUILD:-$ROOT/.constraint-build/$MODE}
FRAGMENT=$ROOT/tools/adapt/qemu/constraint.config
mkdir -p "$B"
B=$(cd "$B" && pwd)
make -s -C "$ROOT" O="$B" tinyconfig
"$ROOT/scripts/kconfig/merge_config.sh" -m -O "$B" \
	"$B/.config" "$FRAGMENT" > "$B/config-merge.log"
make -s -C "$ROOT" O="$B" olddefconfig
while read -r option; do
	grep -qx "$option" "$B/.config" || {
		echo "RESULT: FAIL (missing $option)"; exit 1;
	}
done < <(grep '^CONFIG_[A-Z0-9_]*=y' "$FRAGMENT")
make -s -C "$ROOT" O="$B" -j"${CONSTRAINT_JOBS:-$(nproc)}" \
	KCFLAGS="$FLAGS" bzImage
IR=$B/constraint-initramfs
mkdir -p "$IR"
gcc -O2 -Wall -Wextra -Werror -static \
	-o "$IR/init" "$ROOT/tools/adapt/tests/pipe_constraint.c"
printf 'init\n' | (cd "$IR" && cpio -o -H newc -R 0:0 --quiet) | \
	gzip > "$B/initramfs.cpio.gz"

ACCEL=()
if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
	ACCEL=(-enable-kvm -cpu host)
fi
set +e
timeout "${CONSTRAINT_TIMEOUT:-300}" qemu-system-x86_64 "${ACCEL[@]}" \
	-kernel "$B/arch/x86/boot/bzImage" -initrd "$B/initramfs.cpio.gz" \
	-append "console=ttyS0 panic=-1 oops=panic $INIT_ARGS" \
	-m 1G -smp 2 -no-reboot -display none -monitor none -serial stdio \
	> "$B/qemu.log" 2>&1
STATUS=$?
set -e
grep -aE '^(#|ok |not ok |CONSTRAINT_TEST_RESULT)' "$B/qemu.log" || true
BAD='BUG:|WARNING:|KASAN:|INFO: possible|Kernel panic|Oops:'
BAD="$BAD|general protection fault"
BAD="$BAD|sleeping function called from invalid context"
BAD="$BAD|INFO: trying to register|DEBUG_LOCKS_WARN_ON|invalid opcode"
if [ "$STATUS" -ne 0 ] || grep -aqE "$BAD" "$B/qemu.log" || \
	! grep -aq '^CONSTRAINT_TEST_RESULT: PASS' "$B/qemu.log"; then
	echo "RESULT: FAIL (see $B/qemu.log)"
	exit 1
fi
echo "RESULT: PASS ($MODE)"
