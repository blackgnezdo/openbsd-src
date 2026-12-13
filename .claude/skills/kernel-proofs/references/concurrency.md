# Proving concurrency properties

Learned on a UVM reference-count patch (uao_reference, udv_attach and
udv_detach, uvn_reference, uvm_fault). The method found a use after
free that the patch introduced and a race that was already in the
tree. With the fixes, the same harnesses came back VERIFIED. The worked
example is in `concurrency/`:
- `uvmsched.h` is the scheduler.
- `udv_detach_mt_attlocked/` and `uao_detach_mt_fix/` are two targets.
  They expect the fixed `uvm_device.c` and `uvm_aobj.c` via
  `CBMC_OVERRIDE_DIR` until those fixes are in the tree.
- Mutants go in `mutant_*/` as the README says; they are not kept here.

Neither target builds from what is kept. `udv_detach_mt_attlocked`
includes `../udv_detach_mt/harness.c`, which is not here, and the
fixed `uvm_device.c` and `uvm_aobj.c` (with `uao_list_ref`) are in
neither the tree nor this directory. Read `uao_detach_mt_fix/harness.c`
for the shape of a target; do not quote its result as reproducible.
The next concurrency review commits its patched files as diffs
(`soundness.md` 8).

Extended later on a lost-write fix in `uvm_vnode.c` (munmap, write(2)
and sync(2) on one file): deadlock, lock order, lost wakeup, bounded
liveness and data loss. See "Liveness and deadlock" below; the
scheduler is `concurrency/lwsched.h`, and `concurrency/anchors.sh`
checks reachability when cbmc.sh's coverage is too slow. The three
targets of that review, their mutants and the trace decoder were not
kept: `lwsched.h` calls `lw_ev`, `lw_obj_owner` and `env_evcode` and
reads `kl_env`, which those harnesses defined. The sizes and times
under "Costs met" cannot be rerun. A later round kept its targets (`uvm/sync_detach_*`,
`uvm/uncache_range_*`) on the branch `claude/uvm-lost-write-proofs`,
not merged here; read those for a harness that defines them.

## Writing the properties down first

State each property over named quantities before writing a harness.
For reference counts:
- R(o) is the count of object o, and a *holder* is anything that owns
  one unit of it.
- **No use after free:** no access to o after its pager freed it.
- **Reference only from a holder:** R(o) >= 1 before every
  `*_reference` call. This makes `KASSERT(uo_refs > 0)` safe.
- **0 -> 1 transitions:** they happen only under the lock that orders
  them against the "reached 0, destroy" decision.
- **No lost update:** every writer of the counter is atomic, or all
  writers hold one common lock.
- **Freed exactly once, at 0:** and R(o) equals the number of holders
  once every thread has finished.

Listing every writer and every 0 -> 1 site per pager, by grep, is half
of the review. Both defects were found as a caller that broke
"reference only from a holder":
- `uao_swap_off` references whatever it finds on `uao_list`, including
  an object whose count `uao_detach` has already dropped to 0.
- `udv_attach`, with the patch, increments without the lock that
  `udv_detach` holds across its HOLD test.

**Turn the code's lock annotations into assertions.** A field
annotated `[S,v]` ("set by sync, protected by the vnode") becomes an
invariant over the ghost state: "`u_syncref` set implies sync holds a
reference". Asserting it on the patched code exposed a stale flag that
reading had missed. Then check each annotation against the callers:
an access can rely on a lock the annotation does not name (an
unannotated KERNEL_LOCK), and that lock belongs in the model.

**Decide whether the property needs interleaving at all.** Four
KASAN findings in one round each reproduced on the first or second
run of a sequential harness. Each was a sequential protocol violation
behind a concurrent symptom: a flag left set, a reference taken in
the wrong state, a retry limit, a short read. A nondeterministic input
"another thread set `PG_WANTED` / bumped the sequence" was enough.
Interleaving was needed only for the seqlock reader below. Start with
the sequential form; it is an order of magnitude cheaper.

## Why not CBMC's own threads

CBMC 6.8's thread support (`__CPROVER_ASYNC_`, `pthread_create`) fails
here in three ways:
- With threads it refuses `--pointer-check` ("pointer handling for
  concurrency is unsound", exit 6). `cbmc.sh` always passes that flag,
  and use after free is the property that matters.
- It aborts on any `LIST_REMOVE` inside a thread. An 8-line program is
  enough to show it.
- On amd64, `atomic_*` are inline asm, which CBMC ignores: the memory
  is not changed at all and no warning is given. This holds for every
  target, not only threaded ones; map them to models in `replace`
  (`_atomic_add_int_nv`, `_atomic_sub_int_nv`, `_atomic_inc_int`,
  `_atomic_dec_int`, `_atomic_cas_uint`).

Use CBMC threads only for toy experiments with `--no-standard-checks`.

## Explicit interleaving (`uvmsched.h`)

The program stays sequential, so stock `cbmc.sh` runs it with full
pointer checks, and use after free and double free are CBMC's own
failures.
- **Thread R** runs one real kernel function from start to end.
- **Environment threads** are each a program counter plus a step
  function. A step is the kernel's statements between two
  synchronisation points: one lock section, or one atomic operation.
  It can also be a call to a real kernel function that is atomic at
  that granularity.
- **Enabled steps:** a step runs only when every lock it takes is
  free (`env_enabled`).
- **Interleaving points:** every lock operation, sleep and atomic
  operation of R calls `env_run()`, which runs up to `ENV_BURST`
  enabled steps chosen nondeterministically.
- **End of run:** `env_finish()` lets the environment complete, then
  `main` asserts the final state.
- **Sleeps:** R gives up its interlock, and the environment must wake
  it; a lost wakeup is reported. See "Sleeps" below for what the
  sleep models leave out.
- **Probes:** set `env_off` during set-up to stop interleaving.

What this does not cover, to be stated in every harness comment:
- R's plain loads and stores are not interleaving points. This is
  sound only for accesses that commute with every environment step:
  local data, or shared data read and written under a lock R holds
  from the read to the last use of the value. List R's accesses to
  shared state outside a lock section by reading the function (a
  count tested after the unlock, a flag read before the lock is
  taken). Each one is an interleaving point to add (an `env_run()`
  before it, through a macro in the copy under test) or a line in the
  comment. A patch to a reference-count protocol is likely to add or
  remove exactly such an access.
- `ENV_BURST` and `ENV_FINISH` bound the schedules.
- One object and one instance of each thread.
- Sequential consistency only.
- The environment steps are copies of kernel code, checked by reading.
  Prefer calling the real function inside a step where the whole call
  is atomic, as `uao_detach_mt_fix` calls `uao_list_ref`.

Required checks against a vacuous proof:
- **A variant that must fail:** for example, a holder that references
  without holding a reference (`_v_noref`), or a fault that takes its
  reference after the map unlock.
- **A mutant of the fix that must fail:** the mutant should restore
  the pre-fix behaviour. A mutant that only removes a test can leave
  the change unobserved. In `uao_list_ref`, dropping the `refs == 0`
  test still returned NULL for a dead object, so the mutant came back
  UNQUALIFIED.

## Lock-free readers: a hook at every shared load

`uvmsched.h` interleaves at R's lock operations. A seqlock or
`READ_ONCE` reader takes no lock, so every shared load is a point
where another thread can act. Worked example: `upc/ioseq_read` on
`claude/project-thread-ocrp5s`.

- **The writer is a state machine of single-store steps,**
  deterministic, with a constant step count. Each step is one store
  to shared state, in the writer's program order.
- **A preemption hook** runs the writer for a nondeterministic number
  of steps. Put it in every atomic model, every copy model, and a
  redefined `READ_ONCE` and `membar_*`: `#undef` them after
  `<sys/atomic.h>` and before including the kernel `.c`. If every
  plain shared load of the reader sits between two hooks, this covers
  all sequentially consistent interleavings of its shared accesses.
  Membars become interleaving points, not fences: the result says
  nothing about weaker memory models.
- **Unroll the hook over a constant index.** `for (i = 0; i < N; i++)
  if (pc == i && i < target) step_at(i);` folds at each copy. A loop
  with a `switch` on a symbolic pc was 310k symex steps and did not
  finish; the unrolled form was 67k steps, 342k variables, a 15 s
  check. The rule is the one under "Constant thread indices": keep
  the index constant at each call site.
- **A blocked reader drives the writer to completion** (`while
  (w_inside) w_step();`), rather than `__CPROVER_assume(!w_inside)`,
  which drops the schedules where the writer is mid-section. A writer
  that must wait makes no progress in that step.
- **Linearization ghosts.** Bump the writer's ghost version before
  its release store, not after, or the harness reports false
  violations. Record the ghost at the reader's entry and exit and
  assert that the result equals some version in [entry, exit]. One
  assertion then covers torn, stale and size-mismatched reads.
- **Tearing on a 32-bit machine,** modelled on amd64: the writer
  stores a 64-bit value in two halves, as two steps. Pick test values
  that differ in both halves, or a torn read equals a real one.

## Sleeps

A sleep is where the kernel's schedules and the model's differ most.
Three things to check on every concurrency target.

**What the sleep model returns.** Both schedulers return 0 from
`msleep_nsec`, `rwsleep_nsec` and `tsleep_nsec` after a matching
wakeup, and nothing else. A sleep with a timeout can return
`EWOULDBLOCK` with no wakeup; a sleep with `PCATCH` can return `EINTR`
or `ERESTART`. The caller's error path after such a return (drop a
reference, clear a WANTED flag, leave a list) is where an interrupted
wait goes wrong, and the model never runs it. The UVM code these
schedulers were written for sleeps with `PVM` and `INFSLP` only, so
nothing was lost there. Both headers now assert that form ("sleep:
modelled form"). When that assertion fails on new code, extend the
model: return each error the flags allow, nondeterministically, and
for a timeout do not require a wakeup.

**A wakeup makes the sleeper runnable; it does not run it.** Other
threads can run between the `wakeup()` and the moment R holds its
interlock again, and can make the awaited condition false again.
Kernel code is correct only if it tests the condition in a loop. The
model must let environment steps run in that gap, or `if (busy)
sleep` passes as well as `while (busy) sleep`. `uvmsched.h` has the
gap: its `mtx_enter` and `rw_enter` call `env_run()` before R takes
the lock back. In `lwsched.h` R takes its interlock back directly
(`lw_rw_take`), and steps run there only under `LW_CONTEND` for a
lock the harness declares contended. Check it with a mutant that
turns one `while` around a sleep into an `if`: it must fail. If it
survives, the model lacks the gap.

**Everything that can sleep is an interleaving point.** In the model
that interleaves only at sleeps (below), a function with no body
that can sleep hides one: `malloc` with `M_WAITOK`, `pool_get` with
`PR_WAITOK`, `bread` and `biowait`, `vn_lock`, `uvm_wait`, a
contended `rw_enter`, `copyin` and `copyout` (a page fault). The
common allocation models never sleep. When reading the NOBODY line
and the models of a concurrency target, ask of each name whether the
real function can sleep, in addition to what SKILL.md's hand-back
check 3 asks.

## Liveness and deadlock (`lwsched.h`)

`uvmsched.h` checks safety: its environment steps never block, so it
cannot show a thread waiting for another. `lwsched.h` extends it:
- **Owners.** Every lock, buffer (`B_BUSY`) and busy page records its
  owner: R or an environment thread. An environment thread may hold
  one across its steps, such as a vnode lock or a buffer, so R may
  have to wait.
- **R waits by running the others.** `R_WAIT(cond, msg)` gives up R's
  kernel lock and interlock, then runs enabled environment steps
  (`env_progress`, one call site per thread) until `cond` holds:
  - if no step is enabled and `cond` is false, every thread is blocked
    and `msg` fails ("deadlock", or "lost wakeup" for a sleep);
  - waiting for something the waiter holds itself fails at once
    ("sleeps on a buffer it holds itself").
- **Lock order as ranks.** The harness gives each lock kind a rank
  (`lw_max_rank`). Every blocking acquisition, and every wait for a
  busy page, asserts the waiter holds only lower ranks. This finds an
  inversion even where the bounded schedules never reach the deadlock
  it allows. No sleeping with a mutex held.
- **Liveness as bounded fairness.** After R returns, `env_finish()`
  reports one of three outcomes: all threads done, stuck, or bound
  exhausted. Assert all done, then the final state: nothing held, no
  I/O in flight, counts back to their idle values. Also assert that
  each bound (`ENV_FINISH`, `R_WAITN`) was enough. Otherwise a schedule
  that runs out of steps is silently dropped, and the property is
  vacuous for it.
- **Termination.** cbmc.sh's unwinding assertions, including on the
  scheduler's own loops: a thread that never finishes fails them.

Where threads interleave:
- **Only at sleeps, when every path holds KERNEL_LOCK.** This was true
  of munmap, write(2) and sync here, and it shrinks the model a lot.
  It is sound only if every path holds the lock: check it by reading,
  and state it.
- **An outside holder of a lock** (a fault or the pagedaemon on the
  same object) is a bounded `LW_CONTEND` sleep at R's acquisition.
  This is the only way an outside thread enters the model.
- **Releases are not interleaving points.** A step right after a
  release commutes to R's next acquisition (a left mover). The
  condition is the same as for plain loads and stores above: between
  the release and its next interleaving point R touches no shared
  state that an environment step writes. A value R reads after
  dropping the lock breaks it.
- **`lwsched.h`'s `mtx_enter` is not an interleaving point either.**
  That was right for the one mutex of the lost-write model, taken
  with the vmobjlock held. In a target where R takes a mutex with no
  such lock held, add `env_run()` there.
- **Every environment step boundary releases the kernel lock.** That
  allows more schedules than the kernel has, not fewer. More
  schedules keep "no execution fails" and "every thread finishes"
  valid. "Stuck" is different: it depends on what is enabled in a
  state, so it is as good as `env_enabled` is exact (`soundness.md`
  1). A guard that leaves out a lock the step takes hides a deadlock;
  one that names a lock the step does not need invents one.

### Rotate R across the threads

The thread that runs real code is the only one checked against the
tree; the others are copies. Make one target per role (R = munmap,
R = write(2), R = sync), each with the other two as environment
copies:
- A mutant only counts in a role where its function is R. In a role
  where it is a copy, "no failures" proves nothing.
- Each copied function is real code in some other role, which is the
  best available check on the copy.

### Data-loss properties: ghost versions

To check for a lost write, give the data version numbers, not
contents:
- 0 is the disk, 1 a store through the mapping, 2 write(2)'s data.
- Every page and block carries its version; every pageout and copy
  moves versions.

Assert:
- no clean resident page holds an older version than the block
  (stale clean page);
- no dirty or busy page does (stale dirty page);
- no pageout writes an older version over a newer one (lost write);
- at the end, the block holds the newest version.

Each is a separate assertion, so a partial fix shows which one it
fixes: 6aa41a14d fixed only the stale clean page.

### Costs met

- **cbmc.sh's location coverage** (`--cover location`) did not finish:
  158k goals. Run the check with `CBMC_NO_COVER`, which cbmc.sh labels
  UNQUALIFIED when nothing fails. Then check the anchors with
  `concurrency/anchors.sh`: a `__CPROVER_cover` on each anchor line and
  `--cover cover`, a handful of goals. Report the pair as "no failures,
  anchors reached", not as VERIFIED.
- **`LIST_REMOVE` through `le_prev` in a copied step** made the formula
  explode. Replace it in the copy with a removal from the one-element
  list; the real function keeps the macro.
- **Constant thread indices.** Write the scheduler loops so a thread's
  guard is a constant at each unrolled call site. A step that cannot be
  enabled there (R holds the kernel lock) then drops out of the
  formula.
- **Cut paths to fit memory.** One mutant target replaced a callee
  with `__CPROVER_assume(0)`. A violation found on the paths that
  remain is still real; say what was cut.
- **`lwsched.h` with the kernel lock modelled** was intractable for
  the sync/detach targets; a variant of `env_run` that does not take
  or release the kernel lock (`env_run_nokl`) made them run. Use it
  only where the "only at sleeps" condition above holds.
- **Bounds that must agree.** `R_WAITN` (the wait count) must be at
  least the total number of steps of all environment threads, and the
  unwind bound of the scheduler loops that total plus one. Otherwise
  the "bound was enough" assertion or the unwinding assertion fails
  for the harness, not the kernel.
- **Constant flags at call sites.** Passing `cond ? PGO_FREE : 0` to
  the real `uvn_flush` timed out in symex (`vars=0`); two calls, each
  with a constant flag, verified in 13 s. The same applies to any
  flag word the callee switches on.
- **Out of memory with no verdict.** A wait-on-busy variant of
  `uvn_free_clean` ran out of memory, and none of the sync/detach
  targets reached a qualified VERIFIED. Report those targets as
  having no verdict (`soundness.md` 12).
- Sizes for scale: 3 threads, 14 to 16 environment steps after R, and
  `ENV_BURST` 2 checked in 1 to 7 minutes with 3 to 17 million
  variables.

## Pitfalls met

- **An environment step copied from code the fix changes goes stale.**
  `uao_detach_mt` copies the old `uao_swap_off`, so it stays VIOLATED
  after the fix; the fix needed a new target that calls the real
  function. Likewise, `udv_detach_mt` chooses its copy of `udv_attach`'s
  increment by probing whether `udv_reference` takes the lock. A fix
  to `udv_attach` alone does not change the probe.
- **`MUTEX_ASSERT_LOCKED` in kernel code:** the scheduler's mutexes
  record owner 1 (R) or 2 (environment), not a cpu. Include
  `<sys/mutex.h>` before the kernel file, then `#undef` it and define it
  as `__CPROVER_assert((mtx)->mtx_owner != 0, ...)`.
- **A CAS retry loop in a step:** the whole step is atomic, so the
  retry path is not explored. Say so, or make the CAS an interleaving
  point of R instead.
- **`CBMC_TRACE` out of memory** on the larger targets: add
  `--slice-formula` to `opts` (not in `cbmc.sh` yet). A failed
  unwinding assertion cannot be traced at all; raise that loop's
  bound to find which loop it is, or anchor inside it.
- **`concurrency/anchors.sh` needs `--object-bits 12`** in its OPTS
  on the larger models, and anchors on statements: an `if` line
  takes the comma-expression prefix but is not reported as covered.
  A variant that fails inside a gated window also shows the window
  is reachable.
- **The harness defines the scheduler's helpers.** `lwsched.h` calls
  `lw_ev`, `lw_obj_owner` and `env_evcode` and reads `kl_env`; every
  harness that includes it must define them.
- **A schedule the kernel lock forbids.** A pagein race that needs
  two CPUs was reproduced only because the scheduler lets the pagein
  interleave anywhere. That is more executions than the kernel has
  (`soundness.md` 1): before reporting such a counterexample, check
  by reading whether KERNEL_LOCK or a NOLOCK syscall path permits it,
  and state which in the entry.
- **Ask for traces decoded to source lines,** one line per step with
  thread and file:line. That made the counterexamples of the
  lost-write review checkable by a reader who did not build them.
- **`uvmsched.h`'s `KERNEL_LOCK` does nothing without
  MULTIPROCESSOR,** so the kernel lock was never an interleaving point.
  `lwsched.h` defines `_kernel_lock`/`_kernel_unlock` itself; a harness
  built on `uvmsched.h` that needs the kernel lock must redefine it.
- **Traces of a long schedule are unreadable.** Record a small event
  code at every step and wait (`lw_ev`), and decode the trace into a
  numbered interleaving with a script. The counterexamples in a report
  should be written that way, one line per step.
- **A comment the code no longer matches** ("map locked" in
  `uvn_detach`; munmap calls it after `vm_map_unlock`). Model what the
  code does, check the caller by reading, and report the stale comment.

## What reading must still cover

The harnesses prove the protocol on one object. These still need
reading, and should be reported as reading:
- every caller of the reference functions and which locks it holds;
- performance changes, such as a fault path that now takes the kernel
  lock through `uvn_detach`;
- where a last release can now happen, such as inside `uvm_fault`,
  with whatever the caller holds there.
