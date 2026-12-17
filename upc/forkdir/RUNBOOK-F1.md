# F1: runtime check of the fork directory-reference ordering

Change under test ("fork: take directory references after sleeping
allocations"): `fdcopy()` takes the `fd_cdir`/`fd_rdir` references after its
last sleeping allocation, and `process_new()` calls `fdcopy`/`fdshare` just
before `membar_producer()` and the `allprocess` insertion. Otherwise a mount's
`checkdirs()` can walk `allprocess` while a fork sleeps between copying the
parent's cwd and inserting the child. The child then keeps the covered
directory as its cwd.

The change is already in UPC-complete.diff (since 6e38c8c67), so every UPC
kernel run so far (GU4/GU5/AO4/AO5/AH*/GH*) has it. No earlier suite raced a
fork with a mount over the forking process's cwd, though. The CBMC target
`regress/sys/cbmc/kern/fork_dirref` (branch claude/fork-dirref-cbmc-17974388111482)
proves the ordering with two assumptions. F1 checks those assumptions at
runtime and tests the race directly:

1. **Kernel lock.** fork and mount hold the kernel lock across these paths,
   so they interleave only where one of them sleeps. `f1-kernlock-asserts.diff`
   adds `KERNEL_ASSERT_LOCKED()` at the dir copy in `fdcopy`, at the
   `allprocess` insertion in `process_new`, and at the start of `checkdirs`.
   A panic on one of these is a real finding: something forks or mounts
   without the lock. This also covers kthread_create from an unlocked
   context.
2. **The race itself.** `progs/forkmount.c` runs the race: 4 threads fork
   continuously, 2 threads churn mmap so that `uvmspace_fork` sleeps on the
   map lock, and the main thread mounts a read-only FFS (vnd2) over its own
   cwd. Every child classifies its cwd after the mount has returned. With
   `-n 32` (fd_lastfile past NDFILE), `fdcopy` also sleeps in its
   `mallocarray`.

The CBMC counterexamples say the old order loses no reference. The only
failure is a stale cwd, which is what forkmount counts.

## Files

- `upc/forkdir/f1-revert-order.diff`: puts the old order back (both halves),
  for the power check.
- `upc/forkdir/f1-kernlock-asserts.diff`: the three asserts.
- `upc/tests/progs/forkmount.c`, `upc/tests/suites/forkmount.sh`,
  `upc/tests/batch-F1.sh`.

Both diffs `patch -p1 --dry-run` clean on 6e38c8c67. kern_fork.c,
kern_descrip.c and vfs_syscalls.c are identical there and on the current
claude/hammer2-cbmc-fixes. forkmount.c passes `clang -Wall -Wextra
-fsyntax-only` against OpenBSD headers. It has not been run: this container
has no VM.

## Steps

The base is the commit of AO5/GU5 (T14). The two diffs are alternatives, so
don't stack them.

    B=$(awk '{print $1}' ~/upck/kern/AO5/COMMIT)
    git checkout -b f1new $B
    patch -p1 --dry-run < upc/forkdir/f1-kernlock-asserts.diff && patch -p1 < upc/forkdir/f1-kernlock-asserts.diff
    git commit -am 'F1: kernel lock asserts at fdcopy dir copy, allprocess insert, checkdirs'
    git checkout -b f1old $B
    patch -p1 --dry-run < upc/forkdir/f1-revert-order.diff && patch -p1 < upc/forkdir/f1-revert-order.diff
    git commit -am 'F1: old order (power check only, never land)'
    tests/buildk.sh AF1 <f1new> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh AF0 <f1old> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GF0 <f1old> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    tests/batch-F1.sh

Each forkmount run is 2 x 600 s (fd 0 and fd 32). The whole batch takes
about 1.5-2 h. FM_SECS=... in the environment changes the length.

| step | kernel | expect |
|---|---|---|
| old-AF0, old-GF0 | old order | `FAIL forkmount stale=N`, N > 0 in at least one of fd0/fd32. This shows the test can see the bug. If both show stale=0, the test has no power and the new-order PASS proves nothing: report the `INFO rounds=` lines (forks per round) |
| new-AF1 | new order + asserts, KASAN | `PASS forkmount-fd0`, `PASS forkmount-fd32`, `stale=0 parent_stale=0 other=0`; no assertion panic, KASAN or witness line naming fd_dirmtx/fdlock |
| new-GU5 | new order, GENERIC.MP | as AF1 (no asserts) |
| stress-AF1 | new order + asserts | as the earlier stress runs on AO5; no `kernel diagnostic assertion "_kernel_lock_held()"` |

How to read the counters in `INFO rounds=`:

- `ok` is the number of children that saw the new root.
- `nomount` counts children from rounds whose mount failed. These are not
  checked.
- `forks_per_round` should be well above 1. Otherwise no fork can be in
  flight when the mount happens.
- `unmount_busy` counts retries while late children still held the mount.
  These are harmless.

## What F1 still leaves open

The race of a NOLOCK chdir/fchdir/chroot whose `namei` returned the covered
directory before the mount covered it is a different window, not fork's.
This change does not close it, and forkmount does not test it. Kernel
threads (`FORK_SHAREFILES`) are covered only by the insertion assert.
