> Historical snapshot (2026-11-22/23). Current contract and review fixes: `tools/adapt/handoff/4-constraint.md`.

# Adaptive pipe constraints: day-one implementation and handoff

Historical report for commit `926ad2207`. The subsequent day-two implementation
and current integration contract are described in `pipe-adaptive-constraints.md`.

Branch: `feat/pipe-constraints`, based on vanilla `main` at `6a0d8f9`.

## Implemented

- `pipe->adapt.user_set` is initially false because `alloc_pipe_info()` uses
  `kzalloc()`. It becomes true only after a successful `F_SETPIPE_SZ`, including
  a same-capacity request. A failed request preserves its previous value.
- This state belongs to the pipe, so both endpoints, duplicated descriptors,
  and inherited descriptors share it. It remains set across global off/on.
  Future statistics resets must not clear it.
- `pipe_adapt_get_config()` copies one consistent set of controls.
- `pipe_adapt_allowed_locked()` checks enabled and user_set while the caller
  holds `pipe->mutex`. This only establishes eligibility; it is not a size or
  budget authorization.
- The sysctl handler parses into a temporary unsigned integer and commits only
  a valid complete configuration. Invalid writes leave all control values intact.
  Writers are serialized, and readers copy the configuration under a short
  spinlock. No user-memory access occurs under the spinlock.

These controls do **not** yet activate automatic resizing. There is no read/write
adaptive hook, size-clamping implementation, budget gate, or apply function in
this commit. Setting enabled=1 only changes the eligibility check.

## Controls

| `/proc/sys/fs/` entry | Default | Accepted values |
| --- | --- | --- |
| `pipe-adaptive` | 0 | 0 or 1 |
| `pipe-adaptive-min-pages` | 2 | Power of two, at least 2, no greater than max |
| `pipe-adaptive-max-pages` | 1 MiB / PAGE_SIZE | Power of two, at least min, at most `(1U << 31) >> PAGE_SHIFT` |

All entries have mode 0644. Bounds count capacity slots, not occupied buffers or
resident memory. Defaults are 8 KiB and 1 MiB with 4 KiB pages. Existing pipes are
not traversed when controls change. A future request may finish using the snapshot
it already acquired. These are global controls, matching the existing pipe
controls, not per-network-namespace settings.

With CONFIG_SYSCTL=n the controls are not registered and enabled stays zero.
Registration failure leaves the feature disabled and returns an initcall error.

## Proposed team contract: not yet agreed or implemented

Policy and resize owners should review this contract before connecting hooks:

```c
unsigned int pipe_adapt_constrain(struct pipe_inode_info *pipe,
                                 unsigned int requested_slots);
int pipe_adapt_apply_locked(struct pipe_inode_info *pipe,
                           unsigned int requested_slots);
```

- Both run with pipe->mutex held. Policy supplies a nonzero power-of-two slot
  count; current capacity means no requested change.
- The automatic apply path must enforce off and user-set opt-outs. All automatic
  resize calls must use that path rather than bypassing it through the raw helper.
- Constrain preserves the requested direction, respects configured bounds and
  pipe-max-size, and never shrinks below occupied slots. It does not reserve
  budget. No valid interval means leave the pipe unchanged.
- The final grow path atomically charges the increase to pipe->user, validates
  the returned total, and rolls back on denial or allocation failure. A read-only
  precheck is not sufficient for concurrent pipes owned by the same user.
- Shrink accounting is reduced only after the mechanical resize succeeds.
  The resize owner must review common accounting for manual, automatic, and raw
  selftest paths so an unsuccessful shrink cannot lend temporary budget.
- Proposed automatic behavior: enforce existing soft/hard page limits even for
  privileged callers; zero means no limit and equality is allowed. Existing
  manual F_SETPIPE_SZ capability rules remain unchanged.
- Accounting has exactly one owner: the common resize transaction. Constraint
  code must not charge the same change a second time.
- An unsuccessful automatic optimization must not replace the read/write result.
  Callers must discard pointers into pipe->bufs and old ring indices across resize.
- Future policy statistics initialization must preserve user_set after creation.

No messages have been sent to teammates and no team agreement is implied by this
document. Day two owns size clamping and budget integration; day three owns
failure injection, concurrent budget tests, and final integration.

## Day-one verification

The standalone runner works on the complete Linux source tree and does not depend
on merging feat/eval or feat/resize into this branch:

```sh
bash tools/adapt/run_constraint_day1.sh selftest
bash tools/adapt/run_constraint_day1.sh production
```

Requires gcc with static libc, make, flex, bison, bc, libelf development headers,
cpio, gzip, and qemu-system-x86_64. Build output defaults to the ignored
`.constraint-build/{selftest,production}` directories. Override with
CONSTRAINT_BUILD (use separate directories for the two modes), CONSTRAINT_JOBS,
or CONSTRAINT_TIMEOUT. The runner builds an isolated kernel, boots QEMU, checks
the test verdict, and rejects kernel warnings. It never installs a host kernel.

The selftest-only `_IOR('P', 0x81, __u32)` ioctl returns bit 0 for user_set and
bit 1 for current eligibility. It cannot resize or mutate the pipe. It is absent
without `KCFLAGS=-DPIPE_ADAPT_SELFTEST`; production mode verifies ENOTTY.
The existing feat/resize test ioctl at 0x80 remains a separate raw resize test.
The 0x81 allocation is a proposed team reservation and must be reconciled with
future test interfaces.

Tests cover controls, rejected writes, new-pipe defaults, same-size and shrinking
manual requests, invalid/occupied/permission-denied requests, dup/fork sharing,
off/on persistence, and unprivileged sysctl permissions. The test restores the
control values it reads at startup on normal completion. It changes global
settings and should run inside the dedicated QEMU guest, not a shared host.

On Windows this workspace uses sparse checkout to avoid Linux AUX filenames.
Run builds in a complete source tree on a native Linux filesystem. A temporary
verification tree can be created with `git archive HEAD | tar -x -C <directory>`
after committing, or export origin/main and overlay the listed modified files.
The original feat/eval harness is used in a separate verification tree to record
baseline and regression results; its commits are not merged into this branch.

## Remaining work

- Confirm the proposed interface, defaults, automatic privilege behavior, and
  accounting edit ownership with policy/resize/evaluation owners.
- Implement constrain/apply, size normalization and bounds, and atomic budgets.
- Test failed allocation rollback and simultaneous grows/shrinks.
- Connect the policy hooks and ensure read/write return values are preserved.
- Integrate constraint tests with the common evaluation harness when that work
  reaches main; keep the day-one production/selftest distinction.

## Validation recorded on 2026-11-18

Ubuntu WSL2, x86-64, GCC 9.5.0, QEMU 8.2 with software emulation:

- Unmodified main plus feat/eval tools: 10 smoke checks and benchmark execution
  passed before applying this branch.
- Day-one selftest kernel: 35 checks passed with KASAN, lockdep, and atomic-sleep
  debugging enabled; no runtime kernel warning was detected.
- Kernel without PIPE_ADAPT_SELFTEST: 20 checks passed, including absence of the
  state-observation ioctl.
- Existing feat/eval smoke suite on the changed kernel: 10 checks each with
  adaptive controls off/on passed, together with benchmark execution. Raw resize
  tests were skipped because main does not contain the feat/resize helper. These
  runs verify compatibility, not adaptive performance.
- A separate x86-64 kernel with CONFIG_SYSCTL disabled built successfully.
- git diff --check and checkpatch passed. The generic new-file MAINTAINERS notice
  was excluded from the final checkpatch run. Existing toolchain/vanilla build
  warnings are not claimed to be eliminated.

The colleague branches were used only as verification inputs, not merged into
feat/pipe-constraints. Windows-side logs are saved in the locally ignored
`.constraint-results/` directory.
