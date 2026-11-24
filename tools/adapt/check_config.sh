#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Validate the actual output config, including when --no-build is used.
set -euo pipefail
PROFILE=${1:?profile required}
CONFIG=${2:?config required}
require_on() {
    grep -qx "CONFIG_$1=y" "$CONFIG" || {
        echo "RESULT: FAIL ($PROFILE requires CONFIG_$1=y)"; exit 1;
    }
}
case "$PROFILE" in
    merge)
        for name in PROVE_LOCKING KASAN DEBUG_ATOMIC_SLEEP; do
            require_on "$name"
        done
        ;;
    perf)
        for name in PROVE_LOCKING KASAN DEBUG_ATOMIC_SLEEP LOCKDEP; do
            if grep -qx "CONFIG_$name=y" "$CONFIG"; then
                echo "RESULT: FAIL (perf requires CONFIG_$name disabled)"
                exit 1
            fi
        done
        for name in HYPERVISOR_GUEST PARAVIRT KVM_GUEST; do
            require_on "$name"
        done
        ;;
    *) echo 'RESULT: FAIL (unknown config profile)'; exit 2 ;;
esac
require_on DEBUG_FS
