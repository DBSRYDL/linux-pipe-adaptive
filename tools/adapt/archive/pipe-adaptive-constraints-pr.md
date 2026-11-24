> Historical snapshot (2026-11-22/23). Current contract and review fixes: `tools/adapt/handoff/4-constraint.md`.

# Align adaptive constraints with the shared C interface

The constraint branch used separate state, sysctl names and apply entrypoints,
which conflicted with the shared README/stub. This change integrates the
docs/readme and feat/signal stub prerequisites and moves constraints into
fs/pipe_adapt.c with the shared allowed/resize API and slots-based controls.

allowed checks the effective clamped target without changing pipe/UID state.
resize recomputes that target and atomically reserves the creator's growth
budget in the common fs/pipe.c transaction. An advisory success never bypasses
the final check. Failed growth restores its reservation; shrink releases credits
only after successful ring replacement. A 64-slot pipe holding 19 slots can
partially satisfy a request for 8 at 32 slots. Successful F_SETPIPE_SZ, including
a same-size call, preserves the user's capacity through a shared opt-out flag.

The branch retains the resize owner's attributed prerequisites, uses one sysctl
table and adds shared atomic debugfs counters. Automatic growth applies creator
soft/hard budgets even for root; existing manual capability exemptions remain.
Private fault/race/advisory controls and policy index 99 are selftest-only.

The common runner builds a static BusyBox initramfs and checks named off/on
256 MiB transfers, fcntl sizes, unprivileged caps, full-pipe EAGAIN and four
writers/four readers. It also runs the constraint suite and rejects incomplete
logs, duplicate results, kernel warnings and abnormal guest exits.

Validation on x86-64 WSL2/GCC 9.5/QEMU 8.2:

- config-test selftest: 10 named smoke checks and 114 constraint checks pass.
- config-test normal kernel: 10 named smoke checks and 32 constraint checks pass.
- config-perf and CONFIG_SYSCTL=n kernel builds pass.
- Seven host log-validator tests pass, including failure rejection cases.

The final handoff scenarios also cover a manually selected 128 KiB pipe with
unchanged resize counters under repeated oscillator I/O, plus three-pipe
unprivileged soft-only and hard-only oscillator runs. They assert aggregate
capacity/accounting, denial counters and payload integrity through real ticks.

Signal collection and production policy remain stubs; feat/signal-impl is not
included. The real read/write call chain is exercised with the selftest-only
oscillator. Policy/static-key integration and baseline/performance experiments
remain with their owners. These tests do not establish performance results.

Reproduction, migration and review points:
[C integration report](pipe-adaptive-c-integration.md) and
[shared runner guide](../tools/adapt/README.md).
Please review the C contract, automatic root budget semantics, common accounting
callback and private test opcodes before merging through an approved PR.

This file is a prepared description; it does not create or comment on a PR.
