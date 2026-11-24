> Historical snapshot (2026-11-22/23). Current contract and review fixes: `tools/adapt/handoff/4-constraint.md`.

# Adaptive pipe constraints: current contract and day-two handoff

> Historical pre-C interface report. Current team names, sysctls and reproduction are in `pipe-adaptive-c-integration.md`; the recorded earlier validation remains historical evidence.

Branch: `feat/pipe-constraints`.

The day-one controls and user opt-out are now connected to an actual constrained
resize entrypoint. This branch includes the resize owner's original helper and
raw test ioctl as prerequisite commits (upstream `08825f5` and `2b0b13e`, locally
cherry-picked as `fcf4ff238` and `90fcf46be`). Their author attribution is retained.
The state-observation ioctl from day one was preserved when resolving the shared
switch insertion. No team agreement is implied by these implementation choices.

## Entry points and locking

```c
unsigned int pipe_adapt_constrain(struct pipe_inode_info *pipe,
                                 unsigned int requested_slots);
int pipe_adapt_apply_locked(struct pipe_inode_info *pipe,
                           unsigned int requested_slots);
```

Both require a live initialized pipe with pipe->mutex held. Units are buffer
slots, each representing PAGE_SIZE bytes of capacity. A target must be a nonzero
power of two no larger than `(1U << 31) >> PAGE_SHIFT`, matching the existing
representable byte-size range.

Constrain previews a capacity without charging, allocating or resizing. It
returns the current capacity on an invalid, opted-out or infeasible request.
It does **not** authorize a raw resize. Policy should pass its original target
to apply, which independently runs constrain and the final budget transaction.
The raw pipe_resize_locked() interface remains available for the resize module
and selftests; it bypasses budgets and opt-outs. Automatic policy must not use it.

Apply returns:

| Result | Meaning |
| --- | --- |
| 0 | Changed successfully, unchanged target, or deferred by constraints |
| -EINVAL | Zero, non-power-of-two, or unrepresentable target |
| -EPERM | Automatic growth would exceed the UID budget |
| -EBUSY / -ENOMEM | Mechanical resize failure; net accounting unchanged |

Compare pipe->buffers before/after if the caller needs the actual change. A
caller must preserve read/write's original result on optimization failure and
must discard old pipe->bufs pointers and ring indices across a successful resize.
These policy call sites have **not** been added: policy integration is still
pending. Merely enabling the sysctl does not cause autonomous grow/shrink yet.

## Size rules

- Global off and successful manual F_SETPIPE_SZ opt-out defer valid requests.
  Invalid requests return -EINVAL before the eligibility check.
- An unchanged target is a no-op, even if current capacity is outside new bounds.
- Effective maximum is the smaller of adaptive max and pipe-max-size in slots.
  A non-power-of-two system cap is rounded down defensively.
- Clamp grow into the configured interval. A raised minimum can increase the
  policy target and a lowered maximum can reduce it. If the result is not above
  current capacity, defer rather than turning grow into shrink.
- For shrink, also raise the lower bound to the next power of two covering
  pipe->nrbufs. An empty feasible interval defers the request; otherwise clamp the
  policy target into it. If the result is not below current capacity, defer
  rather than turning shrink into grow. This allows an existing pipe to reach a
  lowered maximum or raised minimum instead of repeatedly proposing the same
  out-of-range target without making progress.
- If minimum exceeds effective maximum, defer both directions until controls or
  occupancy permit a valid request. Config changes never traverse existing pipes.
- Config snapshot semantics are unchanged: in-flight operations may finish using
  the snapshot acquired before an administrative change.

Example: current=64, occupancy=19, target=8, min=2, max=256 gives a 32-slot
shrink. After data drains, another target=8 can reach 8. Scheduling that later
request belongs to the policy module; no pending-target timer is stored here.

## One accounting transaction

Manual F_SETPIPE_SZ, raw kernel resize and automatic apply share the private
pipe_resize_accounted_locked() helper in fs/pipe.c. Constraint previews never
change user->pipe_bufs. The charged user is always pipe->user (the creator), even
when a different UID later operates an inherited or transferred descriptor.

Growth:

1. Atomically add new-old through the existing account_pipe_buffers().
2. Check its returned post-reservation total, not a prior read-only estimate.
3. For automatic requests, enforce both soft/hard limits for every caller,
   including root. Zero disables a limit; equality is accepted.
4. Manual requests preserve the existing capability exemptions. Raw requests
   preserve the resize module's no-limit contract.
5. On rejection or allocation failure, atomically remove precisely new-old.
6. On success, retain the charge. Kernel-originated growth wakes waiting writers;
   manual wakeup behavior is unchanged.

Shrink first changes the buffer array, then subtracts old-new. An unsuccessful
shrink never temporarily releases credits to another pipe. This order now applies
to all three paths. Unchanged capacities do not allocate or alter accounting.

Reservations can temporarily increase the observed counter above a limit before
a rejected operation rolls back. Other operations can conservatively fail while
such a reservation is outstanding. Existing privileged manual operations and raw
selftests may deliberately exceed limits; this API does not revoke their rights
or promise a global cap against those bypass paths. Runtime lowering of limits
also does not evict existing capacity. Over-budget shrink remains permitted.

## Selftest interfaces and reproduction

All eight private ioctls are compiled only with PIPE_ADAPT_SELFTEST:

| Request | Argument / result |
| --- | --- |
| `_IO('P', 0x80)` | Raw target slot count (resize owner's original interface) |
| `_IOR('P', 0x81, __u32)` | State bits: user_set=1, eligible=2 |
| `_IO('P', 0x82)` | Actual constrained apply target slot count |
| `_IOR('P', 0x83, __u64)` | Atomic creator accounting total, including reservations |
| `_IO('P', 0x84)` | Arm next buffer-array allocation: fail=1, pause=2 |
| `_IO('P', 0x85)` | Release the paused allocation without taking pipe->mutex |
| `_IOR('P', 0x86, __u32)` | Allocation state: armed bits, entered=4, timeout=8 |
| `_IOR('P', 0x87, __u32)` | Observe waiting_writers to prove writer blocking |

Scalar resize arguments are checked before narrowing from unsigned long to
unsigned int. The production build must expose none of these test interfaces.
The test-only raw interface bypasses permission/limit checks, so use the dedicated
guest rather than an untrusted-user system. Test opcode reservations need team
review before combining additional test interfaces.

The historical runner filename is retained for compatibility, but it now runs
the complete current constraint suite on a full Linux source tree:

```sh
bash tools/adapt/run_constraint_day1.sh selftest
bash tools/adapt/run_constraint_day1.sh production
```

Dependencies and CONSTRAINT_BUILD/JOBS/TIMEOUT are documented in the day-one
report. Use separate output directories for selftest and production. For the
existing feat/eval suite, overlay its tools in a separate verification checkout,
reuse the current selftest kernel, and run its run_qemu_test.sh --no-build.
Its raw resize tests can now be required instead of skipped.

## Remaining team integration

- Independent day-three reliability work is implemented in
  `pipe-adaptive-constraint-reliability.md`, including allocation failures,
  synchronized budget races, manual/automatic mixtures, lifecycle/data stress,
  control races, and a negative mutation control.
- Confirm root automatic-budget semantics and common accounting edits with the
  resize/policy owners. These are implemented defaults, not a recorded agreement.
- Connect policy's safe read/write hooks. Review lock ownership, pointer lifetime,
  optimization failure handling, and preservation of user_set during stats reset.
- Consolidate test interfaces and harnesses with the evaluation owner, review the
  final diff, and use the prepared PR description. No performance improvement is
  claimed by the functional tests or software-emulated QEMU timings.

## Validation recorded on 2026-11-18

Ubuntu WSL2, x86-64, GCC 9.5.0, QEMU 8.2 software emulation:

- Expanded constraint selftest: 68 checks passed, including actual grow/shrink,
  dynamic bounds, wrapped data, occupied-slot preservation, soft/hard equality
  and rejection, net reservation rollback, root/manual distinction, creator UID
  identity, and closing/reopening without leaked accounting.
- Production kernel: 23 checks passed; all four private test interfaces absent.
- Existing feat/eval suite: 16 checks each with controls off/on passed, including
  raw resize tests, per-user accounting, writer wakeup and multi-reader/writer
  stress. Benchmark programs also exited successfully; no performance claim.
- A separate CONFIG_SYSCTL-disabled x86-64 kernel linked successfully.
- KASAN, lockdep and atomic-sleep debugging were enabled for QEMU test kernels;
  the runners detected no runtime kernel warning.
- git diff --check and checkpatch passed (only the generic new-file MAINTAINERS
  notice excluded). Pre-existing vanilla/toolchain build warnings remain.

These sequential budget checks and existing raw/manual stress tests do not
replace the deterministic concurrent automatic-budget and allocation-failure
tests recorded in the day-three report. Logs are in the locally ignored
`.constraint-results/` directory with `day2-` prefixes; day-one logs were preserved.
