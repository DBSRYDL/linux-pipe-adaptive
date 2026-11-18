# Add guarded adaptive pipe resizing with creator budgets

Adaptive sizing needs one resize entrypoint that preserves user-selected
capacities and applies capacity/UID limits before changing a pipe. This change
adds pipe_adapt_apply_locked(): it bounds the policy target, atomically reserves
growth against the creator's accounting, rejects excess growth and rolls back
failure. Shrink releases credits only after its buffer-array replacement succeeds.

For example, a 64-slot pipe holding 19 slots can satisfy an 8-slot shrink request
at 32 slots without losing data. A successful F_SETPIPE_SZ permanently opts that
pipe out of automatic resizing, including same-capacity settings and settings
made while adaptive mode is off.

## Behavior and review points

- Default off; configurable minimum/maximum automatic capacity in slots.
- Global pipe-max-size and occupancy constrain automatic requests without
  reversing grow/shrink direction. Bounds changing at runtime do not stall
  progress on feasible requests or immediately traverse existing pipes.
- Charge pipe->user even when a different UID operates the descriptor.
- Automatic growth obeys soft/hard limits, including root. Existing manual
  capability exemptions remain. Please confirm this automatic privilege policy.
- Manual, automatic and raw resize share one accounting implementation. The raw
  resize helper remains a trusted bypass; policy must call the checked entrypoint.
- The resize owner's helper/ioctl prerequisite commits are included with their
  original attribution (upstream 08825f5 and 2b0b13e).

Review production behavior in fs/pipe_adapt_constraint.c and the common resize
transaction in fs/pipe.c. Extra per-pipe fields, failure/pause controls and private
ioctls are guarded by PIPE_ADAPT_SELFTEST and absent from normal builds.

## Validation

The runnable suite and reproduction instructions are in
Documentation/pipe-adaptive-constraint-reliability.md. Coverage includes:

- Sequential bounds, opt-out, creator UID and accounting checks.
- Deterministic grow/shrink ENOMEM and paused-allocation budget interleavings.
- Barrier-started soft/hard budget and manual/automatic races.
- Verified sleeping-writer wakeup, fork/dup/last-close accounting, concurrent
  configuration writes, and exactly-once integrity of 12,000 records during
  automatic resizing.
- Normal-kernel absence of every test interface and CONFIG_SYSCTL-disabled build.
- Existing off/on raw/manual smoke, accounting, wakeup and stress regressions.
- A separate wrong-order shrink mutation to prove detection of speculative credits.

Exact run results are recorded in the reliability report. The test environment is
x86-64 Ubuntu WSL2, GCC 9.5.0 and QEMU software emulation with KASAN/lockdep enabled.
This validation is not a performance measurement or cross-architecture claim.

Recorded results: 94/94 constraint checks, 27/27 production checks, 16/16 existing
checks in each off/on mode, and a successful SYSCTL-disabled kernel build. The
separate wrong-order shrink mutation failed only its three intended checks.

## Integration follow-up

Policy/read-write hooks are pending and runtime enabling alone does not initiate
autonomous resizing. Hook callers must hold pipe->mutex, invalidate old buffer
pointers/indices across resizing, and preserve the original read/write result on
optimization failure. Confirm shared accounting, privilege semantics and private
test opcodes with the resize/policy/evaluation owners before integration.

This file is a prepared PR description; it does not itself create a GitHub PR.
