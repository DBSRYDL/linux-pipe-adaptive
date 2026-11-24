#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Regenerate full shared configs from x86_64_defconfig in a Linux checkout.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
B=${ADAPT_CONFIG_BUILD:-$ROOT/.adapt-build/config-generation}
mkdir -p "$B/test" "$B/perf"
B=$(cd "$B" && pwd)
make -s -C "$ROOT" O="$B/test" x86_64_defconfig
C=$B/test/.config
for option in MODULES NET BLOCK PCI USB SOUND DRM PCMCIA SCSI ATA MD \
    MEDIA_SUPPORT WIRELESS WLAN INPUT ACPI EFI VIRTUALIZATION HYPERVISOR_GUEST \
    X86_MCE SECURITY SELINUX SECURITY_SELINUX SECURITY_APPARMOR INTEGRITY \
    AUDIT BTRFS_FS EXT4_FS EXT2_FS EXT3_FS FUSE_FS NFS_FS CIFS; do
    "$ROOT/scripts/config" --file "$C" --disable "$option"
done
for option in 64BIT SMP PRINTK TTY SERIAL_8250 SERIAL_8250_CONSOLE \
    BLK_DEV_INITRD RD_GZIP BINFMT_ELF DEVTMPFS DEVTMPFS_MOUNT PROC_FS SYSFS \
    SYSCTL PROC_SYSCTL DEBUG_FS MULTIUSER FUTEX POSIX_TIMERS HIGH_RES_TIMERS \
    DEBUG_KERNEL PROVE_LOCKING KASAN DEBUG_ATOMIC_SLEEP DEBUG_LIST STACKTRACE \
    SLUB KALLSYMS IKCONFIG IKCONFIG_PROC; do
    "$ROOT/scripts/config" --file "$C" --enable "$option"
done
"$ROOT/scripts/config" --file "$C" --set-str SYSTEM_TRUSTED_KEYS ''
make -s -C "$ROOT" O="$B/test" olddefconfig
cp "$C" "$ROOT/tools/adapt/config-test"
cp "$C" "$B/perf/.config"
for option in PROVE_LOCKING KASAN DEBUG_ATOMIC_SLEEP DEBUG_LOCK_ALLOC LOCKDEP \
    LOCK_STAT DEBUG_LIST DEBUG_SPINLOCK DEBUG_MUTEXES DEBUG_WW_MUTEX_SLOWPATH \
    DEBUG_PREEMPT; do
    "$ROOT/scripts/config" --file "$B/perf/.config" --disable "$option"
done
for option in HYPERVISOR_GUEST PARAVIRT KVM_GUEST; do
    "$ROOT/scripts/config" --file "$B/perf/.config" --enable "$option"
done
make -s -C "$ROOT" O="$B/perf" olddefconfig
cp "$B/perf/.config" "$ROOT/tools/adapt/config-perf"
echo 'Generated tools/adapt/config-test and config-perf'
