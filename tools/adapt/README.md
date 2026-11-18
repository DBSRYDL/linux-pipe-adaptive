# tools/adapt: tests and benchmarks for adaptive pipe sizing

Everything here runs in userspace. Nothing in this directory is built into the
kernel.

| Path | What it is |
| --- | --- |
| `run_qemu_test.sh` | Builds a small test kernel, boots it in QEMU and prints `RESULT: PASS` or `RESULT: FAIL`. Run it before every merge into `main`. |
| `qemu/adapt.config` | Kernel config fragment for the test kernel (on top of `tinyconfig`). lockdep, KASAN and atomic-sleep checks are on. |
| `qemu/init.c` | `init` of the test initramfs. Runs the tests and resets the VM. |
| `tests/pipe_smoke.c` | Functional tests: `F_SETPIPE_SZ` behaviour, data integrity across resizes, per-user accounting, a resize stress test, and direct tests of `pipe_resize_locked()`. |
| `bench/pipebench.c` | Producer/consumer benchmark. Measures elapsed time, writer blocked time, pipe-full ratio, capacity over time and context switches. |
| `bench/run.py` | Runs `pipebench` over workloads A-D and capacity modes, prints medians, writes a CSV. |

## Functional test (QEMU)

```
tools/adapt/run_qemu_test.sh
```

Needs gcc with a static libc, make, flex, bison, bc, libelf, cpio, gzip and
`qemu-system-x86_64`. The build directory is `.adapt-build/` in the tree
(ignored by git); the console log is `.adapt-build/qemu.log`.

The script fails when a test fails, when the VM does not finish, or when the
kernel log contains a BUG, WARNING, KASAN or lockdep report.

### The test ioctl

`pipe_resize_locked()` has no caller until the policy code exists. To test it
anyway, `fs/pipe.c` has an ioctl that calls it directly:

```c
ioctl(fd, _IO('P', 0x80), nr_slots);   /* PIPE_ADAPT_IOC_RESIZE */
```

It is compiled only with `KCFLAGS=-DPIPE_ADAPT_SELFTEST`, which
`run_qemu_test.sh` always passes. It skips every permission and limit check,
so never enable it in a kernel that runs untrusted users. On a branch without
`pipe_resize_locked()` the ioctl tests are skipped.

### Adaptive on/off

`init` looks for `/proc/sys/fs/pipe-adaptive`. If it exists, the tests run
twice (0, then 1). The name is a placeholder until the team fixes the sysctl
name: change `ADAPT_SYSCTL` in `qemu/init.c` and `--sysctl` in `bench/run.py`.

## Benchmark

```
cd tools/adapt/bench
gcc -O2 -o pipebench pipebench.c
./run.py                 # fixed 64K and 1M
sudo ./run.py --adaptive # also with the pipe size left alone
```

Use `pipebench -s 0` (what `--adaptive` does) to measure adaptive sizing. A pipe
whose size was set with `F_SETPIPE_SZ` is treated as user-sized and is not
adapted.

| Workload | Producer | Consumer | Expectation |
| --- | --- | --- | --- |
| A burst | ~37 MiB/s | runs 30 ms, pauses 15 ms | larger capacity is faster until ~590 KiB |
| B bottleneck | ~37 MiB/s | always slower (~19 MiB/s) | capacity does not help |
| C phase change | 2, then 37, then 2 MiB/s | runs 30 ms, pauses 15 ms | grow in the middle phase, shrink after it |
| D rare burst | ~37 MiB/s | pauses 15 ms every 3 s | almost no gain from capacity |

Columns of `pipebench` (one CSV line, `-H` prints the header):

`cap_start, elapsed_ms, mibps, blocked_ms, blocked_ratio, blocks, full_ratio,
avg_occ, avg_cap, cap_min, cap_max, cap_changes, w_vcsw, w_ivcsw, r_vcsw, r_ivcsw`

- `blocked_ratio`: time the writer waited for free space / elapsed time
- `full_ratio`: share of 0.5 ms samples with occupancy >= 90% of the capacity
- `avg_cap`, `cap_changes`: time-averaged capacity and number of observed size
  changes, from `F_GETPIPE_SZ` sampled every 0.5 ms (a change that is undone
  within 0.5 ms is not seen)

### Where to measure

Timing inside QEMU without KVM is not meaningful. Use the QEMU run only for
PASS/FAIL. Take performance numbers on real hardware, or in QEMU with KVM and
pinned CPUs, and say which one in the results.

## Not done yet

- Reading kernel-side counters (grows, shrinks, `-EBUSY`): waits for the
  decision on how the kernel exports them.
- Baseline numbers on 5.4.214.
