# K4: undo the block move when a HAMMER2 data write runs out of memory

## What K3 and K3b showed

| run | result |
|---|---|
| K3 fsx2big, fsx, indirect (AH3, RB_SCAN fix) | pass; no KASAN in any K3/K3b run |
| K3 growfs-dd | v1 and v2 pass with the stale 2 GB header zeroed |
| K3 indirect | pass, no harness hang (h2stop fix) |
| K3 pressure (AH3/GH3/AH3i) | ENOMEM latched as before: EIO, forced unmount, fsck clean |
| K3b pressure (AH3b/GH3b/AH3bi) | worse: **corruption**. fsck_hammer2 after umount fails (`Bad HAMMER2_CHECK_XXHASH64` on data block 0x35dc0010, GH3b), memhog reads 0x00 where it wrote 0x47, `hammer2_chain_testcheck` on modified data chains (AH3b, AH3bi) |

K3b removed the latch, so flushes now committed what the latch had been
hiding: the copy-on-write window flagged as the open item in
K3-ENOMEM-fixB.md. In `hammer2_assign_physical` the data chain gets its
new location from `hammer2_chain_create`/`_resize`/`_modify` before
`hammer2_io_newnz` allocates the device buffer. When that allocation (or a
later step) fails with ENOMEM:
- a flush commits the new block reference, whose block was never written
  (bad check in fsck, testcheck on reload);
- the retry's read-modify-write reads that unwritten block (zeros for an
  INITIAL chain) instead of the old data, so the rewritten block is wrong
  (memhog 0x00).

With the latch (K3) the volume header was never written after the error,
which is why fsck stayed clean there.

## Patches (on h2k3b; clang -fsyntax-only clean)

1. `k4-h2-write-undo.diff` (HAMMER2, hammer2_strategy.c only):
   `hammer2_assign_physical` records the chain's block reference and
   INITIAL flag before resize/modify, or that it created the chain over a
   hole. On an ENOMEM-only failure, in assign_physical itself or in the
   data write that follows (`hammer2_write_block`, the compression path),
   `hammer2_write_undo` restores data_off, methods, check, bytes and
   INITIAL, or deletes the new chain (never block-mapped, so the delete
   does not modify the parent). The block allocated meanwhile stays
   allocated until bulkfree finds it unreferenced.
2. `k4-h2-ioerr-diag.diff`: `hammer2_upc_io` prints which step failed
   (`k4: rmw read|write|beyond EOF failed inum .. off .. error .. thread ..`),
   ENOMEM at most 1/s, other errors the first 64 then 1/s. K3b still had
   `writeback error 5` right after the first ENOMEM and its source is
   not identified.

## Steps

    git checkout -b h2k4 h2k3b
    patch -p1 < upc/hammer2/k4-h2-write-undo.diff
    patch -p1 < upc/hammer2/k4-h2-ioerr-diag.diff
    git commit -am 'K4: undo the block move on ENOMEM + upc_io diag'
    tests/buildk.sh AH4 <h2k4> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GH4 <h2k4> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    git checkout -b h2k4i h2k4
    (add "#define UPC_BACKING_INJECT 16" above the first #include of
     sys/uvm/uvm_pc_backing.c)
    git commit -am 'K4: inject 1/16 writeback alloc failures'
    tests/buildk.sh AH4i <h2k4i> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/batch-K4.sh

| step | kernel | expect |
|---|---|---|
| pressure-AH4 / -GH4 | AH4, GH4 | no testcheck, guest fsck_hammer2 after umount clean, content verifies; record every `k4:` line |
| inject-pressure / inject-stress | AH4i | same, under forced failures |
| fsx | AH4 | regression |
| fsx2big x2 | AH4 | RB_SCAN: two more clean runs of the K2 reproducer |

Push at once on a testcheck line, a fsck_hammer2 failure or a content
FAIL: those mean the undo misses a path.
