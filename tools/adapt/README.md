# Shared QEMU merge tests and adaptive constraint tests

Run from a complete Linux source checkout on a Linux filesystem. Windows sparse
checkouts are for editing; export the branch into WSL/ext4 before building.

```sh
bash tools/adapt/run_qemu_test.sh
bash tools/adapt/run_qemu_test.sh --selftest
```

The default run builds a normal kernel. The selftest run enables private test
interfaces for deterministic allocation failure, paused-budget races, and the
index-99 policy oscillator. Neither run installs a kernel on the host.

## Dependencies

GCC with static libc, make, flex, bison, bc, libelf/libssl development headers,
cpio, gzip, Python 3, qemu-system-x86_64 and a **static** BusyBox. On Ubuntu use
build-essential, flex, bison, bc, libelf-dev, libssl-dev, cpio, gzip, python3,
qemu-system-x86 and busybox-static. ADAPT_BUSYBOX can select another static binary.

## What is checked

BusyBox init mounts devtmpfs, proc, sysfs and debugfs. With adaptive off and then
on it runs five required named checks:

1. 256 MiB pipeline with byte-pattern and checksum validation.
2. F_SETPIPE_SZ/F_GETPIPE_SZ sizes and rounding.
3. Unprivileged growth beyond pipe-max-size returns EPERM.
4. A nonblocking full writer returns EAGAIN at the actual capacity.
5. Four writers and four readers deliver 16,000 distinct records exactly once,
   including every payload byte.

The constraint suite checks normal-kernel absence of test interfaces or the full
selftest bounds/UID accounting/fault/concurrency/lifecycle suite. It verifies the
shared allowed/resize contract and real read/write tick path using the oscillator.

Both guest exit status and host log validation must succeed. Every named off/on
result must appear exactly once, constraint results must be complete/contiguous,
both final verdicts must be present, and kernel/duplicate-sysctl warnings fail.
Timeouts fail. Test the parser's rejection cases with:

```sh
python3 tools/adapt/tests/test_validate_qemu_log.py
```

## Configuration and logs

config-test and config-perf are full configs from x86_64_defconfig, with devices
unused by this initramfs-only guest disabled. Test enables PROVE_LOCKING, KASAN,
DEBUG_ATOMIC_SLEEP and DEBUG_FS. Perf disables the first three and dependent
lock-debug checks while retaining DEBUG_FS. Regenerate on Linux with:

```sh
bash tools/adapt/generate_configs.sh
```

| Variable / option | Meaning |
| --- | --- |
| ADAPT_BUILD | Output, default `.adapt-build/common-{mode}` |
| ADAPT_JOBS | Build parallelism, default nproc |
| ADAPT_TIMEOUT | Guest timeout seconds, default 300 |
| ADAPT_BUSYBOX | Static BusyBox executable |
| `--no-build` | Reuse output; mode must match |
| `--config path --build-only` | Alternate-config build; not a merge test |

QEMU uses 1 GiB RAM and four vCPUs, with KVM only when /dev/kvm is usable. Logs
are under tools/adapt/logs/ and ADAPT_BUILD/qemu.log. Build/log outputs are ignored.

```sh
ADAPT_BUILD=.adapt-build/perf bash tools/adapt/run_qemu_test.sh \
    --config tools/adapt/config-perf --build-only
```

Merge tests require debug checks enabled. Perf builds are for controlled KVM or
hardware experiments; a build/smoke success is not a performance result.
run_constraint_day1.sh remains a legacy fast tinyconfig runner, not the shared
merge gate. Historical reports retain earlier interface names and measurements.
Current contract: README.md and Documentation/pipe-adaptive-c-integration.md.
