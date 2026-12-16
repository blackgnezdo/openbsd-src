# K3: fix B for the writeback page shortage, the RB_SCAN use-after-free, the indirect harness hang

Design and reasoning: `K3-ENOMEM-fixB.md`. Base: h2k2 (h2k1e + K2 diffs).

## Patches (`patch -p1`; clang -fsyntax-only clean on TH-equivalent + fix A + K2)

1. `k3-backing-pagereserve.diff` (UPC): `UVM_PC_BACKING_PAGERESERVE`; page
   daemon, reclaim workers and the syncer get `UVM_PGA_USERESERVE` for
   writeback backings. HAMMER2's `hammer2_io_alloc_pages` passes it.
2. `k3-h2-enomem-retry.diff` (HAMMER2): `HAMMER2_ERROR_ENOMEM`; ENOMEM in
   the data writeback path keeps the pages dirty (EAGAIN to UPC) and is not
   latched in `pmp->write_error` or wsync.
3. `k3-backing-diag.diff`: replaces the K1c diagnostic. Same line format
   plus `reserve_pd`, `thread <comm>` and `reserve 0|1`; failing step
   "km_alloc" (no longer "km_alloc(kd_trylock)"). With
   `-DUPC_BACKING_INJECT=N` it fails every Nth PAGERESERVE allocation made
   by the page daemon or a reclaim worker (reported as "inject failed").
4. `k3-newfs-stalehdr.diff` (userland, newfs_hammer2): see "growfs" below.
5. `k3-rbscan-inprog.diff` (HAMMER2): fix for the K2-AH2-fsx2big KASAN
   use-after-free in `hammer2_chain_tree_RB_SCAN`. See "RB_SCAN" below.
   Applies with or without 2.
6. `k3-harness-h2stop.diff` (harness, `upc/tests/suites/fs-hammer2.sh` as
   of eefcff771): fixes the K2 indirect hang. Apply in the upc checkout.

h2k2's `sys/uvm/uvm_pc_backing.c` carries the K1c diagnostic, whose
hunks overlap 1 and 3. Remove it first (`patch -R -p1 <
k1c-backing-diag.diff` if it reverses cleanly, else delete the
`upc_backing_diag` function and its calls by hand so the file is TH + fix
A), then apply 1, 2, 3 in that order.

## Steps

1. Trees and kernels:

       git checkout -b h2k3 h2k2
       (remove the K1c diag as above)
       patch -p1 < upc/hammer2/k3-backing-pagereserve.diff
       patch -p1 < upc/hammer2/k3-h2-enomem-retry.diff
       patch -p1 < upc/hammer2/k3-backing-diag.diff
       patch -p1 < upc/hammer2/k3-rbscan-inprog.diff
       git commit -am 'K3: fix B (writeback reserve + ENOMEM retry) + diag + RB_SCAN inprog'
       tests/buildk.sh AH3 <h2k3> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
       tests/buildk.sh GH3 <h2k3> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
       git checkout -b h2k3i h2k3
       (add "#define UPC_BACKING_INJECT 16" above the first #include of
        sys/uvm/uvm_pc_backing.c)
       git commit -am 'K3: inject 1/16 paging-thread writeback alloc failures'
       tests/buildk.sh AH3i <h2k3i> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)

2. newfs fix (only for the growfs step): apply `k3-newfs-stalehdr.diff`,
   rebuild newfs_hammer2 and restage it into guest-h2.raw as in K1 setup.
   If restaging is inconvenient, run step growfs-dd instead.

3. `tests/batch-K3.sh` (all steps), summary in logs/summary-K3.txt.

| step | kernel | expect |
|---|---|---|
| pressure-AH3 / pressure-GH3 | AH3, GH3 | K1d's pressure-2G: no "block I/O error 12", no writeback error, plain umount succeeds (no -f), fsck_hammer2 clean, content verifies. Any diag line: record step, thread, reserve flag |
| inject-pressure | AH3i | "inject failed" n > 0 in the diag; still no latched error, umount ok, content verifies. Any `hammer2_chain_testcheck` line = the H2 window (failed write after CoW) being hit: push at once |
| inject-stress | AH3i | same under fsstress |
| fsx | AH3 | nommap + sync/reopen/big regression vs K1d |
| growfs | AH3 + fixed newfs | v1 and v2 both pass |
| growfs-dd | AH3, stock newfs | v2 passes when the stale header at 2 GB is zeroed before newfs (confirms the cause) |
| fsx2big | AH3 | the K2-AH2-fsx2big rerun (sync during fsstress): no KASAN in `hammer2_chain_tree_RB_SCAN`. K2 hit it once, so one pass is weak evidence |
| indirect | AH3 | completes with `END rc=` instead of UPCRUN HANG; an `h2stop:` line means a loop ignored the kill (the ps lines after it say why) |

Push at once on a panic, KASAN report, testcheck message, or content FAIL.

## growfs v2 failure in K2 (not a kernel or K2-patch bug)

K2-AH2-growfs: v1 remount now passes (f99b7e78d works). The v2 control then
fails to mount, EDOM, `hammer2_chain_testcheck: failed: chain inode
...040a ... mir 0000000000000010`. Cause: v1 was grown to ~4 GB, so a
valid v1 volume header sits in slot 1 (2 GB). `newfs_hammer2 -V 2 -s 1G`
writes headers only for slots inside 1 GB (`mkfs_hammer2.c`, loop over
`HAMMER2_NUM_VOLHDRS` stops at `vol->size`). The kernel's
`hammer2_read_volume_header()` reads every slot that fits on the media
(4 GB partition) and mounts the one with the highest mirror_tid, which is
the stale v1 header, whose tree points into blocks the new newfs
overwrote. On the first v1 mount the log shows "#1: bad magic"; on the
v2 mount it does not, so slot 1 was valid. DragonFly upstream has the same
newfs loop and the same kernel scan. The newfs diff zeroes every header
slot between the new fs size and the end of the media.

## RB_SCAN use-after-free (K2-AH2-fsx2big)

`hammer2_flush_core` scans a parent's children with RB_SCAN while holding
`parent->core.spin`. The port's RB_SCAN (hammer2_rb.h) saves
`RB_NEXT(best)` before calling `hammer2_flush_recurse`, which refs only
the current child and drops the spinlock. A concurrent
`hammer2_inode_repoint -> hammer2_chain_drop` removes the saved next chain
from the tree and frees it; the scan then reads its RB link (KASAN at
`hammer2_chain_tree_RB_SCAN+0x26b`, freed by `hammer2_chain_drop`).

DragonFly avoids this in sys/tree.h: RB_HEAD carries `rbh_inprog`, every
RB_SCAN links its `scan_info` there, and `RB_REMOVE` advances any scan
whose saved next node is the one being removed. The port kept the comment
("Any item may be deleted while the scan is in progress") but OpenBSD's
RB_HEAD has no such list.

The diff adds the list to `hammer2_chain_core` (`rbinprog`, protected by
`core.spin`) and `_INPROG` variants of RB_SCAN/RB_REMOVE in hammer2_rb.h.
All three `RB_REMOVE`s of the chain tree (`hammer2_chain_lastdrop` path and
the two delete paths) already run under the parent's `core.spin`, and both
RB_SCAN callers (flush, `hammer2_chain_find`) hold it while the scan steps,
so the list needs no new lock. Inserts during a scan can still be skipped,
as in DragonFly.

## indirect harness hang (K2, both kernels)

The suite shell sat in `wait` inside `umnt` for an hour while the sampler
loop kept printing `h2 ctr`; the kernel was idle with no locks held. The
`( while sleep ...; done ) &` loop outlived its `kill`. Why it ignored the
TERM is not known. The diff makes the loops exit when `umnt` removes a run
file, bounds the wait with a 60 s watchdog that prints the process group
and then sends SIGKILL, so a repeat shows the cause instead of hanging.
