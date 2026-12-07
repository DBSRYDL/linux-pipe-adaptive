#!/bin/bash
# runvm-mixed.sh KERNEL CELL OUTPREFIX [EXTRA_APPEND] [TIMEOUT]
set -u
K=$1; CELL=$2; OUT=$3; EXTRA=${4:-}; TO=${5:-3600}
D=$(cd "$(dirname "$0")" && pwd)
BASE=${V3_MIX_BASE:-$HOME/lpa-final-v2/v2/A-full.cpio.gz}
IRD=$HOME/lpa-v3/mixed-initrd.cpio.gz
SIG=$(cat "$D/init-mixed" "$D/pbnew" | sha256sum | cut -c1-16)
if [ ! -s "$IRD" ] || [ "$(cat "$IRD.sig" 2>/dev/null)" != "$SIG" ]; then
    T=$(mktemp -d "${TMPDIR:-/tmp}/v3mix.XXXXXX"); mkdir -p "$T/bin"
    cp "$D/init-mixed" "$T/init"; cp "$D/pbnew" "$T/bin/pbnew"; chmod +x "$T/init" "$T/bin/pbnew"
    (cd "$T" && find . | cpio -o -H newc -R 0:0 --quiet | gzip) > "$T/overlay.gz"
    cat "$BASE" "$T/overlay.gz" > "$IRD.tmp" && mv "$IRD.tmp" "$IRD" && echo "$SIG" > "$IRD.sig"
    rm -r "$T"
fi
HC=${V3_HOST_CPUS:-0,2,4,6}
{ echo "kernel=$K sha256=$(sha256sum "$K" | cut -c1-16) cell=$CELL extra=$EXTRA"
  echo "initrd=$IRD sig=$SIG base_sha=$(sha256sum "$BASE" | cut -c1-16)"
  echo "host_governor=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor) host_no_turbo=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo) host_cpus=$HC"
  echo "start=$(date -Is)"; } > "$OUT.meta"
T0=$(date +%s)
timeout "$TO" taskset -c "$HC" qemu-system-x86_64 -enable-kvm -cpu host -kernel "$K" \
    -initrd "$IRD" -append "console=ttyS0 panic=-1 oops=panic v3.cell=$CELL $EXTRA" \
    -m 4G -smp 4,sockets=4,cores=1,threads=1 -no-reboot -display none -monitor none \
    -serial stdio </dev/null > "$OUT.console.log" 2>&1
RC=$?
echo "end=$(date -Is) secs=$(( $(date +%s) - T0 )) qemu_rc=$RC" >> "$OUT.meta"
grep -a '^V3ROW' "$OUT.console.log" | tr -d '\r' > "$OUT.rows"
grep -a '^V3TL' "$OUT.console.log" | tr -d '\r' > "$OUT.tl"
ST=OK; WHY=
grep -aq 'V3_DONE runs=[0-9]* failed=0' "$OUT.console.log" || { ST=FAIL; WHY="$WHY no-clean-V3_DONE"; }
[ "$RC" = 0 ] || { ST=FAIL; WHY="$WHY qemu_rc=$RC"; }
grep -aEq 'BUG:|WARNING:|Kernel panic|KASAN|general protection|Call Trace' "$OUT.console.log" && { ST=FAIL; WHY="$WHY kernel-warning"; }
grep -aq 'integrity=FAIL' "$OUT.rows" && { ST=FAIL; WHY="$WHY integrity"; }
echo "$ST$WHY" > "$OUT.status"; echo "$ST$WHY rows=$(wc -l < "$OUT.rows") ($OUT)"
[ "$ST" = OK ]
