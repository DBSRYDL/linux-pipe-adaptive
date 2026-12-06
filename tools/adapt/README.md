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

The resize suite (`pipe_resize`, `RESIZE_TEST` lines) checks that debugfs
`total_slots` follows creation, F_SETPIPE_SZ and release of 1000 pipes with
adaptive off and on, a soft-limited 2-slot pipe, resizes of a wrapped ring, and
that `resize_ns_total` moves only with automatic resizes. Selftest builds add
raw/automatic/partial/failed resizes, oscillator data-integrity runs (one
writer, then four writers and four readers) and a `RESIZE_COST` table. The cost
numbers are valid only from `--perf --selftest` under KVM: the TCG merge guest
uses the 1 ms refined-jiffies clocksource. On a high-resolution clocksource
(tsc, kvm-clock) every successful automatic resize must add to
`resize_ns_total`; on a jiffies-based one 0 ns is accepted.

Both guest exit status and host log validation must succeed. Every named off/on
result must appear exactly once, constraint results must be complete/contiguous,
suite and overall final verdicts must be present, and kernel/sysctl warnings fail.
Timeouts fail. Test the parser's rejection cases with:

```sh
python3 -m unittest discover -s tools/adapt/tests -p "test_*.py"
```

The guest lowers console verbosity to warnings and errors while tests run so
informational printk messages cannot split verdict lines. Before the final
verdict it prints the full kernel ring between `ADAPT_KERNEL_LOG_BEGIN/END`.
The validator scans this dump too: lowering console verbosity does not hide
kernel warnings, lockdep reports or KASAN failures from the gate.

The static `pipe_console_drain` helper calls `tcdrain()` on the guest console
after the final verdict, waiting for queued serial output before reboot. A drain
failure is reported and leaves the guest running so the host timeout fails the
gate. Shutdown no longer relies on a fixed sleep. Host-side Linux tty tests
exercise both a working tty and a rejected non-tty output.

## Configuration and logs

config-test and config-perf are full configs from x86_64_defconfig, with devices
unused by this initramfs-only guest disabled. Test enables PROVE_LOCKING, KASAN,
DEBUG_ATOMIC_SLEEP and DEBUG_FS. Perf disables the first three and dependent
lock-debug checks while retaining DEBUG_FS, and enables HYPERVISOR_GUEST,
PARAVIRT and KVM_GUEST. Regenerate on Linux with:

```sh
bash tools/adapt/generate_configs.sh
```

| Variable / option | Meaning |
| --- | --- |
| ADAPT_BUILD | Output, default `.adapt-build/common-{mode}` |
| ADAPT_JOBS | Build parallelism, default nproc |
| ADAPT_TIMEOUT | Guest timeout seconds, default 300 |
| ADAPT_BUSYBOX | Static BusyBox executable |
| `--no-build` | Reuse output; mode and profile stamps must match |
| `--perf` | Explicit non-merge perf smoke; defaults to config-perf |
| `--config path --build-only` | Alternate-config build; profile requirements still apply |

QEMU uses 1 GiB RAM and four single-core sockets. Explicit sockets are needed
for the ACPI-disabled guest to discover all CPUs through its MP table; the log
validator rejects a guest that did not bring up four CPUs. KVM is used only when /dev/kvm is usable. Logs
are under tools/adapt/logs/ and ADAPT_BUILD/qemu.log. Build/log outputs are ignored.
QEMU's stdin is `/dev/null`; it does not change the invoking terminal's settings
or stop on SIGTTOU when GNU timeout starts a separate process group.

```sh
bash tools/adapt/run_qemu_test.sh --perf --selftest
```

The perf profile uses a separate `.adapt-build/perf-{mode}` directory and emits
`PERF_SMOKE_RESULT`, never a debug merge-gate verdict. The actual output config is
checked on builds and `--no-build`: merge requires sanitizer/lock checks; perf
rejects those checks and requires the guest options. Both profiles run the same
off/on correctness and constraint tests. The selftest profile measures no costs
itself: [3] can use its private controls for isolated resize-cost experiments.

Merge tests require debug checks enabled. Perf builds are for controlled KVM or
hardware experiments; a build/smoke success is not a performance result.
run_constraint_day1.sh remains a legacy fast tinyconfig runner, not the shared
merge gate. Historical reports retain earlier interface names and measurements.
Current contract: README.md and tools/adapt/handoff/4-constraint.md.
Historical reports and serial logs are kept under tools/adapt/archive/.
