#!/bin/bash
# runvm.sh KERNEL PLAN OUTPREFIX [TIMEOUT_S] [MEM]
# Boots KERNEL in a 4-vCPU KVM guest (taskset 0,2,4,6) running PLAN with
# pbnew, then writes OUTPREFIX.console.log, .rows, .tl, .status
# Status: OK only if V3_DONE failed=0 and no kernel BUG/WARNING/KASAN/panic.
set -u
K=$1; PLAN=$2; OUT=$3; TO=${4:-3600}; MEM=${5:-4G}
D=$(cd "$(dirname "$0")" && pwd)
HC=${V3_HOST_CPUS:-0,2,4,6}
IR=$(mktemp -d "${TMPDIR:-/tmp}/v3ir.XXXXXX")
mkdir -p "$IR/bin" "$IR/dev" "$IR/proc" "$IR/sys" "$IR/tmp"
cp "$(command -v busybox)" "$IR/bin/busybox"
cp "$D/pbnew" "$IR/bin/pbnew"; cp "$D/init" "$IR/init"; cp "$PLAN" "$IR/plan"
chmod +x "$IR/init" "$IR/bin/busybox" "$IR/bin/pbnew"
(cd "$IR" && find . | cpio -o -H newc -R 0:0 --quiet | gzip > "$OUT.initramfs.cpio.gz")
rm -r "$IR"
ACC=(-enable-kvm -cpu host)
[ "${V3_TCG:-0}" = 1 ] && ACC=(-cpu max)
GOV=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)
TUR=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null)
{
echo "kernel=$K sha256=$(sha256sum "$K" | cut -c1-16)"
echo "plan=$PLAN sha256=$(sha256sum "$PLAN" | cut -c1-16) pbnew=$(sha256sum "$D/pbnew" | cut -c1-16)"
echo "host_governor=$GOV host_no_turbo=$TUR host_cpus=$HC accel=${V3_TCG:+tcg}${V3_TCG:-kvm} mem=$MEM"
echo "start=$(date -Is)"
} > "$OUT.meta"
T0=$(date +%s)
timeout "$TO" taskset -c "$HC" qemu-system-x86_64 "${ACC[@]}" -kernel "$K" \
    -initrd "$OUT.initramfs.cpio.gz" -append "console=ttyS0 panic=-1 oops=panic ${V3_APPEND:-}" \
    -m "$MEM" -smp 4,sockets=4,cores=1,threads=1 -no-reboot -display none \
    -monitor none -serial stdio </dev/null > "$OUT.console.log" 2>&1
RC=$?
echo "end=$(date -Is) secs=$(( $(date +%s) - T0 )) qemu_rc=$RC" >> "$OUT.meta"
grep -a '^V3ROW' "$OUT.console.log" | tr -d '\r' > "$OUT.rows"
grep -a '^V3TL' "$OUT.console.log" | tr -d '\r' > "$OUT.tl"
ST=OK; WHY=
grep -aq 'V3_DONE runs=[0-9]* failed=0' "$OUT.console.log" || { ST=FAIL; WHY="$WHY no-clean-V3_DONE"; }
[ "$RC" = 0 ] || { ST=FAIL; WHY="$WHY qemu_rc=$RC"; }
if grep -aEq 'BUG:|WARNING:|Kernel panic|KASAN|possible circular|INFO: task .* blocked|general protection|Call Trace' "$OUT.console.log"; then ST=FAIL; WHY="$WHY kernel-warning"; fi
grep -aq 'integrity=FAIL\|result=FAIL\|data_ok=0' "$OUT.rows" && { ST=FAIL; WHY="$WHY integrity"; }
echo "$ST$WHY" > "$OUT.status"
echo "$ST$WHY rows=$(wc -l < "$OUT.rows") ($OUT)"
[ "$ST" = OK ]
