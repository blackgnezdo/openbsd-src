# Proving persistence and write ordering

Learned on ext2fs_makeinode and ext2fs_symlink. The question was why
a patch could drop `ip->i_flag |= IN_CHANGE | IN_UPDATE` when it moved
a symlink's target ahead of the directory entry. A harness that only
checks the in-memory inode cannot answer that: the target is in
memory whether or not it ever reaches the disk. The worked example is
`persistence/symlink_persist/`. Until patch 9 is in the tree,
`sh run.sh` there builds the patched file and a mutant with
`mkp9fix.py` and runs the target on them (about a minute).

## The idea: a ghost copy of what the disk will hold

File systems decide what reaches the disk through dirty marks
(`IN_ACCESS`, `IN_CHANGE`, `IN_UPDATE`, `IN_MODIFIED`) and the update
function that writes the inode when they are set. Model that function
so it keeps a copy of what it wrote:
- **Copy the front of the real update function verbatim.** For
  ext2fs_update that is the read-only test, `EXT2FS_ITIMES`, the early
  return when `IN_MODIFIED` is clear, and the clearing of
  `IN_MODIFIED`. These lines decide whether anything is written; they
  are what is being tested.
- **Replace the I/O with a copy into a ghost structure** (`odin`, a
  `struct ext2fs_dinode`) and a `written` flag. The ghost stands for
  the inode block on disk or in a delayed-write buffer.
- **Keep the two apart when the property is about order.** A
  synchronous update (`waitfor` set: `bwrite`) puts the inode on
  disk before it returns. An asynchronous one (`bdwrite`) leaves it
  in a buffer that the syncer writes later, in no order relative to
  other buffers. One ghost for both is enough for persistence
  ("written, or still marked"). It is not enough for ordering: "X is
  on disk before Y becomes reachable" needs a ghost that only a
  successful synchronous write sets.
- **Let a synchronous write fail** (`waitfor` set) before the copy, so
  the callers' error paths run.
- **Copy whatever the front calls,** verbatim, and add those functions
  to `check_copies.sh`. After upstream's ext2 timestamp change,
  `EXT2FS_ITIMES` calls `ext2fs_set_atime` and its two siblings.

## Properties

State two, over the ghost:
- **Ordering, at the moment something becomes visible.** Put the
  assertion inside the model of the call that makes the object
  reachable (here `ext2fs_direnter`, which enters the name). At that
  point the ghost must already hold the object with its link count
  and mode, and for a symlink its size and target. That is the
  kernel's own comment "Make sure inode goes to disk before directory
  entry", made checkable.
- **Persistence, after the call has fully returned.** That is after
  every `vput` and `VOP_INACTIVE`, not just after the function. Either
  the ghost holds the final state, or the inode is still marked, so a
  later update (the syncer) writes it. "Written, or still dirty" is the
  invariant the dirty marks exist for.

Check one followed byte at an arbitrary position (`j`) rather than the
whole buffer, as the other targets do.

### The gap the worked example had

As first written, `symlink_persist`'s update model set one ghost
(`odin`) for `waitfor` 0 and 1 alike, and the "order:" assertions in
the `ext2fs_direnter` model read it. A mutant that changes
`ext2fs_makeinode`'s `ext2fs_update(ip, 1)` ahead of
`ext2fs_direnter` to `ext2fs_update(ip, 0)` then came back with no
failure: the kernel's "Make sure inode goes to disk before directory
entry" no longer held, and the assertion named after it did.

The target now has a second ghost, `odin_sync`, copied only when
`waitfor` is set and the write did not fail, and the "order:"
assertions read it. The patched file is VERIFIED and the mutant
(`mkp9fix.py ... async`) fails the two "order: ... before its name"
assertions and nothing else. `run.sh` checks both.

## Checks against a vacuous result

- **Assertions that fail separately.** The tree before a patch
  usually fails older assertions too, so a VIOLATED alone does not
  show which property failed. Read cbmc.sh's list of failed
  assertions: each mutant must fail the property it is meant to break,
  and the tree must fail exactly the ones the patch fixes.
- **Mutants of the mark logic:**
  - remove the mark the old code needed (`mutant_noflag`: persist
    fails);
  - move the write after the update that clears the marks
    (`mutant_late`: persist and ordering fail).

Results here:

| code | result |
|---|---|
| patched | VERIFIED |
| tree | only ordering fails |
| `mutant_noflag` | persist fails |
| `mutant_late` | both fail |

## What this level of model does not cover

- **Disk write order between two delayed writes.** `odin` is "on
  disk or in a delayed-write buffer"; the order in which the syncer
  writes two such buffers is not modelled.
- **A delayed write against a synchronous one** was first listed
  here as not modelled, although the patch under review changes
  exactly that: a long symlink's data block is a delayed write
  (`vn_rdwr` without `IO_SYNC`), and the patch moves it ahead of the
  synchronous inode update. A property the patch changes stays on
  the review's list (`soundness.md` 7). It is one assertion in the
  update model, compiled with `ORDER_DATA`: a synchronous write of
  the inode does not carry a pointer to a block whose contents are
  only delayed ("a new block's contents before its pointer", below).
  The tree before the patch does not fail it. The patched file fails
  it and nothing else (`run.sh`, third run). Whether that is
  acceptable for a symlink is the patch author's decision; the
  review has to put it in front of them.
- **Failure of the asynchronous update's read.** The real
  ext2fs_update clears `IN_MODIFIED` before its `bread`, so a failed
  read loses the marks in the kernel too. Leave it out and say so, or
  the persistence property fails for a reason unrelated to the patch.
- **Crashes.** Ordering is checked at the visible event. A crash
  between two synchronous writes is equivalent to stopping at that
  point, so an ordering property over the synchronous-only ghost
  covers it. Nothing else about crashes is modelled.

## Where else this applies

- Any "write X before making it reachable" rule: ffs inode before its
  directory entry, a new block's contents before its pointer.
- Lost-update reviews where a mark or flag is moved, cleared or
  dropped.
- The data analogue, ghost version numbers on pages and blocks, is in
  `concurrency.md` ("Data-loss properties").
