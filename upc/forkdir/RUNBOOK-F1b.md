# F1b: F1 with the exit1/checkdirs fix

## Why

F1's first run (old-AF0, F1-AF0-forkmount.log on claude/upc-kasan-tests
418814f28) panicked in the first forkmount round. KASAN reported an fdescpl
pool use-after-free in `checkdirs+0x85 -> mtx_enter` on a filedesc that
`exit1` had freed (allocated by fdcopy, freed by exit1 -> pool_put).

What happens:

- `exit1()` runs `fdfree()`, which frees the filedesc but clears only
  `p->p_fd`. `pr->ps_fd` still points at the freed memory.
- `exit1()` then releases the kernel lock for `uvm_purge()`.
- Only after that does it run `LIST_REMOVE(pr, ps_list)`.

A mount's `checkdirs()` in that window locks and writes the freed filedesc.
The fork order plays no part in this. kern_exit.c is the same in both F1
trees and in openbsd master, and master's checkdirs dereferences `ps_fd` the
same way. forkmount triggers it because its children exit while the mounts
run. AF1, GU5 and GF0 can hit it too. Read their F1 results only as far as
they got.

CBMC (`regress/sys/cbmc/kern/exit_checkdirs`, branch
claude/fork-dirref-cbmc-17974388111482 39dfa6910) found a second, narrower
case. The walk can also run while `fdfree()` sleeps in the vrele of its last
directory reference. At that point it moves a cwd that `fdfree()` has already
released. The result is a second vrele of the covered vnode and a leaked
reference to the new root.

## Fix

`f1b-checkdirs-exiting.diff` (commit f3b5ca929 on the CBMC branch) makes
`checkdirs()` skip processes with `PS_EXITING`. `exit1()` sets that flag
before `fdfree()`, and `sysctl_file()` already skips such processes the same
way. The exiting process keeps its old cwd and releases it itself. CBMC
status:

- exit_checkdirs: VERIFIED with the fix (1 s). The previous checkdirs is
  VIOLATED on the use of the freed filedesc. With the uvm_purge window taken
  out, it is still VIOLATED on the refcount.
- fork_dirref: still VERIFIED, and its old-order mutants are still VIOLATED.

## Files

- `upc/forkdir/f1b-checkdirs-exiting.diff`: the fix. Apply it first. It is
  clean on 6e38c8c67.
- `upc/forkdir/f1b-kernlock-asserts.diff`: the F1 asserts rebased onto the
  fix. Use it instead of f1-kernlock-asserts.diff, which needs fuzz after the
  fix.
- `upc/forkdir/f1-revert-order.diff`: unchanged. It is clean after the fix.
- `upc/tests/batch-F1b.sh`: the batch.

Order checked on 6e38c8c67: the fix, then f1b-kernlock-asserts or
f1-revert-order, all with no fuzz.

## Steps

    B=$(awk '{print $1}' ~/upck/kern/AO5/COMMIT)
    git checkout -b f1bnew $B
    patch -p1 < upc/forkdir/f1b-checkdirs-exiting.diff
    patch -p1 < upc/forkdir/f1b-kernlock-asserts.diff
    git commit -am 'F1b: checkdirs skips exiting processes; kernel lock asserts'
    git checkout -b f1bold $B
    patch -p1 < upc/forkdir/f1b-checkdirs-exiting.diff
    patch -p1 < upc/forkdir/f1-revert-order.diff
    git commit -am 'F1b: checkdirs fix + old fork order (power check only, never land)'
    tests/buildk.sh AF1b <f1bnew> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GF1b <f1bnew> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    tests/buildk.sh AF0b <f1bold> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GF0b <f1bold> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    tests/batch-F1b.sh

Stop any F1 steps that are still running first. Their kernels lack the fix.

| step | kernel | expect |
|---|---|---|
| old-AF0b, old-GF0b | fix + old fork order | No KASAN/panic. `FAIL forkmount stale=N` with N > 0 in at least one of fd0/fd32 (power check). If both show stale=0, the test has no power: report the `INFO rounds=` lines |
| new-AF1b, new-GF1b | fix + new order + asserts | `PASS forkmount-fd0/fd32`, stale=0 parent_stale=0 other=0, no KASAN, no `_kernel_lock_held` assertion |
| stress-AF1b | same | as earlier AO5 stress runs |

A KASAN report in any run is a new finding. The summary line includes the
first frames of its traces (`#0..#3`). Push the .log file.
