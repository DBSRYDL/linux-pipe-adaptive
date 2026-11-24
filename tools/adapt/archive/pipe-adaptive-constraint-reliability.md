> Historical snapshot (2026-11-22/23). Current contract and review fixes: `tools/adapt/handoff/4-constraint.md`.

# Constraint reliability and team handoff

> Historical pre-C interface report. Current team names, sysctls and reproduction are in `pipe-adaptive-c-integration.md`; the recorded earlier validation remains historical evidence.

This records the independently executable day-three work on
`feat/pipe-constraints`. The production constraint and accounting rules are
unchanged from day two. New kernel fields, observation commands, and controlled
allocation failure/pause hooks exist only in PIPE_ADAPT_SELFTEST builds.

## Deterministic allocation failure

The injection point is immediately before the buffer-array kcalloc, after the
occupied-slot check. It returns the same -ENOMEM result as a failed allocation.
It does not affect pipe creation or unrelated kernel allocations.

Arm the next allocation on one pipe with test ioctl 0x84:

- FAIL=1: one-shot allocation failure.
- PAUSE=2: stop at that allocation boundary.
- FAIL|PAUSE=3: pause, then fail when released.
- Zero cancels an unconsumed arm. Invalid bits are rejected.

The kernel marks ENTERED=4 when it reaches the hook. Status ioctl 0x86 does not
take the pipe mutex, allowing observation while allocation is paused. Release
ioctl 0x85 also avoids that mutex: the allocating thread already holds it. A
30-second kernel timeout bounds a forgotten release, forces failure, and leaves
TIMEOUT=8 observable so a timed-out test cannot pass as an intentional release.
Successful release consumes the arm. Rejected/no-op requests do not allocate and
therefore do not consume it.

Tests validate data, capacity, exact creator accounting, user opt-out state, and
successful retry after one-shot failures. Shrink must not lend credits before
its real allocation succeeds; failed growth must return its prior reservation.

## Deliberate interleavings

All accounting cases create pipes under distinct unprivileged test UIDs. Start
barriers use process-shared C atomics and futexes; synchronization creates no
additional pipes that could pollute the tested UID's budget.

| Scenario | Required observation |
| --- | --- |
| A/B=16 slots each, cap=48; pause A growing to 32 | Counter is 48 including A's reservation; B's growth is denied |
| Fail A's paused growth | Counter returns to 32; B can subsequently grow to 32 |
| 24 paired automatic grows under soft cap=48 | Exactly one success per round; final capacity sum and accounting are 48 |
| Same 24 rounds under hard cap=48 | Same admission and accounting invariant |
| 24 manual/automatic grow races | One transaction wins; only a successful manual request sets user_set |
| A/B=16, cap=40; pause A shrinking to 2, then fail | Counter remains 32 and B cannot borrow the speculative 14 credits |
| Repeat failed shrink through manual and raw paths | The same no-early-credit invariant holds for all three callers |
| 24 same-pipe manual/automatic races | Final capacity is the manual 8-slot selection, regardless of execution order |

Each completed budget race closes every descriptor, creates a fresh pipe, and
checks a 16-slot total to detect persistent accounting leaks across iterations.

## Wakeup, lifecycle, data and controls

- Writer wakeup fills a 16-slot pipe, forks an additional writer, and polls the
  selftest-only waiting_writers query (0x87) until the writer really blocks. No
  reader drains the pipe. An automatic grow to 32 must wake and finish it.
- Lifecycle testing performs 64 create/grow/fork/dup/manual-opt-out/data/close
  cycles with injected grow failures every fourth cycle. An anchor pipe checks
  exact accounting before and after the last duplicated descriptor closes.
- Automatic data stress starts three writers, two readers and one automatic
  resizer at a common barrier. Three writers send 4,000 distinct 64-byte records
  each. Readers check headers, checksums, all 48 payload bytes, per-reader writer
  order, and an atomic exactly-once bitmap. Every record must arrive once; the
  resizer must actually change capacity. Final accounting must equal capacity.
- Concurrent configuration testing performs 150 rounds of enabled/min/max
  writes while another process sends and validates 300 pages and requests
  grow/shrink. The final eligibility state and restored configuration are checked.
- Per-case deadlines and the outer QEMU timeout turn deadlocks into failed runs.
  A timeout is never counted as an expected functional result.

## Negative control

A separate, disposable source copy deliberately restores the wrong shrink order:
subtract old-new before allocation, and restore it if allocation fails. The
correct branch and its normal verification tree are not changed.

The full selftest must then fail specifically the automatic, manual and raw
paused-shrink cases. The local negative-control driver also requires exactly
those three failed checks and an overall FAIL verdict; a compile error or VM
timeout is not accepted as proof. Procedure scripts and captured logs are in the
local `.constraint-results/` directory. This checks that the new cases detect
the targeted bug rather than simply producing a successful run on current code.

## Reproduction

On a full Linux checkout:

```sh
bash tools/adapt/run_constraint_day1.sh selftest
bash tools/adapt/run_constraint_day1.sh production
```

The historical runner name is retained. The default VM timeout is 300 seconds;
CONSTRAINT_TIMEOUT overrides it. Use distinct CONSTRAINT_BUILD paths for the two
modes. The QEMU fragment requires KASAN, lockdep and atomic-sleep debugging and
the runner checks that these settings actually survive config resolution.

The standalone binary also runs as the initramfs init. Its tests change global
sysctls, deliberately pause pipe operations and drop to synthetic test UIDs, so
the dedicated QEMU guest is the intended execution environment. None of these
test commands or allocation-state fields are in the normal kernel build.

## Policy integration contract

The independent constraint layer is ready for integration review. Policy must
provide its desired capacity in slots at a point where pipe->mutex is already
held and no old pipe->bufs pointer or ring index will be used afterward:

```c
/* target_slots comes from the policy; preserve the existing I/O result. */
adapt_err = pipe_adapt_apply_locked(pipe, target_slots);
/* Inspect adapt_err for diagnostics; do not assign it to the I/O result. */
```

Use apply, not a preview followed by raw pipe_resize_locked(). Apply owns the
mandatory opt-outs, bounds, reservation and mechanical resize transaction. A
preview is not an authorization. Runtime sysctl updates use snapshot semantics;
an in-flight request can finish with its previously acquired configuration.

Statistics resets must modify statistics fields individually and preserve
user_set. They must not memset the whole adapt state: selftest builds additionally
contain an initialized completion and allocation controls in that structure.

Team review still needs to confirm root automatic-budget behavior, common resize
accounting ownership, actual read/write hook locations, and test-opcode ownership.
No teammate approval or actual policy hook implementation is implied. Automatic
requests have been exercised through the locked test entrypoint while data flows;
the real policy algorithm and its hook placement remain the policy owner's work.

Performance claims require the evaluation owner's controlled hardware/KVM
measurements after policy integration. Software-emulated QEMU runs here establish
functional invariants and bug detection, not throughput improvement.

## Recorded results (2026-11-18)

Environment: Ubuntu WSL2, x86-64, GCC 9.5.0, QEMU 8.2 software emulation, two
virtual CPUs. KASAN, lockdep and atomic-sleep checks enabled for QEMU test kernels.

| Verification | Result |
| --- | --- |
| Complete constraint and reliability suite | 94 checks passed |
| Production build and all eight private interfaces absent | 27 checks passed |
| Existing raw/manual suite with controls off/on | 16 checks each passed |
| CONFIG_SYSCTL-disabled kernel | Full build passed |
| Wrong-order shrink negative control | Only the three targeted shrink checks failed, as required |
| C test compilation with -Wall -Wextra -Werror | Passed |
| git diff --check and checkpatch | Passed; generic new-file MAINTAINERS notice excluded |

The successful data run validated all 12,000 records and their payloads with 523
resize attempts and 507 actual changes. Counts vary with scheduling; the test
requires at least one real capacity change and checks every record exactly once.
The barrier cases exercised 96 paired races in total, plus the deterministic
paused-allocation cases. Lifecycle coverage was 64 cycles, including 16 injected
grow failures. No runtime KASAN/lockdep/kernel warning was detected. Existing
vanilla/toolchain build warnings were not removed.

The mutation copy reported 94 checks with exactly three failures (automatic,
manual and raw speculative shrink credits); normal source reported 94/94 passes.
That expected failure belongs only to the deliberate negative control.

Locally retained logs use `day3-selftest`, `day3-production`, `day3-regression`,
`day3-nosysctl` and `day3-mutation` prefixes in `.constraint-results/`. Earlier-day
logs remain available. The PR description is prepared in
`pipe-adaptive-constraints-pr.md`; a GitHub PR is not created by these files.
