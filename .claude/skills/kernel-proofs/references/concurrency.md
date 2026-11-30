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
  it; a lost wakeup is reported.
- **Probes:** set `env_off` during set-up to stop interleaving.

What this does not cover, to be stated in every harness comment:
- R's plain loads and stores are not interleaving points.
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
- **`CBMC_TRACE` out of memory** on the larger targets:
  `--slice-formula` helps (not in `cbmc.sh` yet).

## What reading must still cover

The harnesses prove the protocol on one object. These still need
reading, and should be reported as reading:
- every caller of the reference functions and which locks it holds;
- performance changes, such as a fault path that now takes the kernel
  lock through `uvn_detach`;
- where a last release can now happen, such as inside `uvm_fault`,
  with whatever the caller holds there.
