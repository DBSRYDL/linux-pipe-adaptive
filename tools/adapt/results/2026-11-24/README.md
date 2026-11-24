# PR #7 review verification — 2026-11-24

Linux 5.4.214; Ubuntu/WSL2 x86-64; GCC 9.5; QEMU 8.2.2 (TCG, no KVM),
1 GiB guest RAM, 4 single-core sockets (guest confirms 4 CPUs), static BusyBox
initramfs. Host kernel not installed. Serial snapshots normalize CRLF/trailing
whitespace and escape non-UTF8 serial bytes as backslash-x hex; no test or kernel
message is removed. Raw serial files remain in the ignored tools/adapt/logs/.

| Command | Checks | Result / full serial log |
| --- | --- | --- |
| `bash tools/adapt/run_qemu_test.sh` | debug config, off/on 10 + constraints 32 | [PASS](production.log) |
| `bash tools/adapt/run_qemu_test.sh --selftest` | debug config, off/on 10 + constraints 126 | [PASS](selftest.log) |
| `bash tools/adapt/run_qemu_test.sh --perf --selftest` | perf config, off/on 10 + constraints 126 | [PASS](perf-selftest.log) |
| `python3 -m unittest discover -s tools/adapt/tests` | 8 log-validator + 5 config-profile cases (with subcases) | PASS (13 tests) |
| `git diff -- fs/pipe_adapt.c | scripts/checkpatch.pl --no-tree -` | incremental kernel diff | 0 errors / 0 warnings |
| `make O=.adapt-build/nosysctl-review fs/pipe_adapt.o` | config-perf with SYSCTL disabled | object compile PASS (not a full kernel/QEMU test) |

New guest regressions distinguish raw/manual resize from automatic counters,
directional-boundary keeps from malformed ranges, occupancy-blocked shrink from
range denial, and successful partial shrink with byte-exact payload preservation.

These are correctness smoke tests, **not performance measurements**. The perf run
does not replace either debug merge gate. Production policy and signal collection
remain stubs in PR #7; index 99 and private controls exist only in selftest builds.

The 5.4 build emits toolchain compatibility warnings from pre-existing x86
assembly, OpenSSL 3 deprecated ENGINE APIs, and the compressed-kernel link. The
guest logs passed the strict kernel warning/KASAN/lockdep/panic validator.

The original `-smp 4` default produced one discoverable CPU with ACPI disabled.
The runner now specifies `4,sockets=4,cores=1,threads=1`; all three logs confirm
four CPUs, and the validator rejects a one-CPU false pass.
