# Proving that a cleanup keeps behaviour

A cleanup (new names, a pointer replaced by an index, a redundant test
removed) claims that the function does the same thing as before.
Rerunning the targets shows that their properties still hold. That
is weaker than the claim: a property no harness states can change
unseen. When the reviewer will ask "is this the same code?", prove
equivalence.

## Whole function: too expensive for a loop

Both versions in one harness, the same inputs, compare every output.
For ext2fs_readdir this ran out of memory at 5.2 million variables,
also with cadical and with smaller bounds. Two copies of a loop that
reads an arbitrary buffer double a formula that was already large.

## One step of the loop, from every state

If the two loops start in corresponding states, and from **every**
pair of corresponding states they
- agree on the loop test,
- take the same branch of the body,
- move to corresponding states and produce the same output,

then they agree on every iteration (induction on the iteration count,
with no bound on it). The harness holds no buffer and no loop: only
the expressions that differ, over arbitrary state. The readdir one
checks in under a second (`equivalence/readdir_step.c`).

Steps:
1. Diff the two loops. Usually the bodies share most of their text;
   list the expressions that differ (loop test, skip test, position
   update).
2. Write the state mapping (old `dp`, new `dirbuf + pos`) and copy the
   differing expressions of both versions into one harness, with the
   state as arbitrary values in a stated range.
3. Assert: same loop test; same branch; same next state on each
   branch.
4. Close the induction (`soundness.md` 5): assert that each next state
   is again in the input range. readdir: `pos <= readcnt + bsize`
   after a skip, `pos <= readcnt` after an entry.
5. Run with arithmetic checks enabled (standalone step models outside
   `regress/sys/cbmc/` are the one exception to the `cbmc.sh`-only
   rule; always bound wall time with `timeout`):
   `timeout 60 cbmc --signed-overflow-check --unsigned-overflow-check --conversion-check --undefined-shift-check step.c`
6. Mutate the new side's expressions (a `>` for `>=`, one test
   dropped, the loop test changed). Each must fail.
7. A test the cleanup removed as redundant: assert the implication
   (`!tail || reclen < EXT2FS_DIRSIZ(namlen) || reclen > blkleft`).
   This proves the claim the commit message makes.

## What it does not cover

- The expressions are copies, so the harness is a model of the code
  and can drift from it. Check the copy against the diff by reading,
  and say so. The shared text of the body is argued by reading too:
  it is the same text on corresponding state.
- Domain facts the code relies on (the block size is a power of
  two) are assumptions. Cite the line that establishes each one
  (`e2fs_sbcheck`), and prefer a superset of the real range.
- Run the existing targets on the new code as well. The step proof
  says nothing about properties of the old code that were wrong.
