# K3b: ENOMEM coverage after K3 pressure-2G (AH3 and GH3 failed the same way)

## What K3 showed

- Trigger: `uvm_pagealloc failed size 65536 free 66 thread upclogical
  reserve 0`. The job was write-behind, not reclaim: upclogical workers
  get UPC_WORKER_RECLAIM only for UPC_RECLAIM-lane jobs
  (uvm_pc_worker.c:3203). The K3 diagnostic prints at most one line per
  second, so the ~50 `error 12` lines that follow (other threads) have no
  diag line of their own.
- Spread to EIO through paths `k3-h2-enomem-retry.diff` did not cover:
  1. RMW read before a partial write: `hammer2_xop_strategy_read` maps
     every error other than ENOENT to EIO (`data blockref I/O error 12`
     -> `writeback error 5`).
  2. `hammer2_cluster_check` returns EIO when the lookup produced no focus
     chain, whatever the chain error was.
  3. `hammer2_freemap_try_alloc` turns a freemap leaf load error into EIO
     (`error 65536` = HAMMER2_ERROR_ENOMEM in the log).
  4. Flush and fsync record their errors with `hammer2_pfs_record_error`
     (`hammer2_inode_chain_sync: unable to fsync inode`), so ENOMEM in
     metadata latched there.
  5. A chain whose load failed keeps `chain->error`; data chains and other
     chains locked with RESOLVE_MAYBE never reload, so the error would
     persist after memory returns.
  6. `hammer2_unmount` keeps the first sync pass's error even if later
     passes succeed.
- The writeback error then poisoned the vnode (memhog `pwrite` EIO) and
  umount (forced unmount after sync error 5).

## Decision on the UPC side: no reserve for write-behind

Write-behind is driven by writers and, per uvm_pc_worker.c, "makes no
promise to release a physical page". Giving it the reserve lets dirtying
processes drain the pages the page daemon and reclaim jobs need. With
ENOMEM non-fatal in HAMMER2, a failed write-behind only leaves the pages
dirty; reclaim-lane jobs (UPC_WORKER_RECLAIM, already covered by
PAGERESERVE) write them when memory is actually needed. If K3b shows
write-behind failures starving progress, the fallback is to add
UPC_WORKER_ACTIVE workers to the PAGERESERVE set.

## Patches (on h2k3; clang -fsyntax-only clean)

1. `k3b-h2-enomem-paths.diff` (HAMMER2):
   - `hammer2_error_nomem()` helper: true when ENOMEM is the only error bit;
   - 1-3 above keep ENOMEM instead of EIO;
   - `hammer2_pfs_record_error` ignores ENOMEM (all callers: flush,
     flush_header, fsync, setattr, truncate). Safe for the flush because
     `hammer2_flush_core` re-flags a chain whose children failed
     ("Errors do not cause deferrals") and `hammer2_flush_header` does not
     write the volume header after an error, so the next sync retries;
   - `hammer2_chain_lock` with RESOLVE_MAYBE retries the load when
     `chain->error == HAMMER2_ERROR_ENOMEM`, which clears the error on
     success;
   - `hammer2_unmount` forgets an ENOMEM from an earlier sync pass when a
     later pass runs.
2. `k3b-backing-diag.diff` (on top of k3-backing-diag): the first 32
   failures always print (then 1/s), and the injection also hits UPC
   write-behind workers (`p_pageio_worker != 0`), the K3 trigger.

## Steps

    git checkout -b h2k3b h2k3
    patch -p1 < upc/hammer2/k3b-h2-enomem-paths.diff
    patch -p1 < upc/hammer2/k3b-backing-diag.diff
    git commit -am 'K3b: ENOMEM stays transient in read/cluster/freemap/flush/lock paths'
    tests/buildk.sh AH3b <h2k3b> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/buildk.sh GH3b <h2k3b> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
    git checkout -b h2k3bi h2k3b
    (add "#define UPC_BACKING_INJECT 16" above the first #include of
     sys/uvm/uvm_pc_backing.c)
    git commit -am 'K3b: inject 1/16 writeback alloc failures'
    tests/buildk.sh AH3bi <h2k3bi> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/batch-K3b.sh

| step | kernel | expect |
|---|---|---|
| pressure-AH3b / pressure-GH3b | AH3b, GH3b | diag lines may appear (write-behind, reserve 0) but no `writeback error`, no pwrite EIO, plain umount succeeds, content verifies |
| inject-pressure / inject-stress | AH3bi | "inject failed" n > 0 from upclogical/pagedaemon threads; same expectations. A `hammer2_chain_testcheck` line = the open copy-on-write window (K3-ENOMEM-fixB.md H2): push at once |
| fsx | AH3b | nommap/sync/reopen/big regression |

What would still fail and why it matters: an ENOMEM path that still ends in
EIO prints `writeback error 5`; the log line just before it names the path.
A livelock (pages refused forever) shows as UPCRUN STALL with the
pagedaemon or upclogical in the ps output; that would argue for giving
write-behind the reserve.
