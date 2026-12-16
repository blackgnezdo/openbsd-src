# K1: ENOMEM writeback failure, fix options

## Cause (K1, K1b, K1c on AH1/AH1d)

`uvm_pc_backing_alloc()` gets its kernel VA with
`km_alloc(..., &kv_any, &kp_none, &kd_trylock)`. With kd_trylock, `uvm_map()`
fails as soon as another thread holds the kernel_map lock. K1c showed this is
the only step that fails (`km_alloc(kd_trylock) failed ... free 390915`):
charge, malloc, uvm_pagealloc and pmap_enter never did.

- FFS (`ffs_cg.c`) uses backing groups as an optional cache and falls back to
  bread, so a failure costs nothing.
- HAMMER2 keeps every device block in a backing group.
  `hammer2_io_alloc_pages` -> ENOMEM -> `hammer2_io_load` retries once ->
  the DIO fails -> the chain write fails -> `pmp->write_error` is latched
  (sticky) -> every later pageprepare/write returns EIO, umount needs -f, and
  all uncommitted data is lost (K1c: fsck_hammer2 finds an empty fs).
- Secondary: after the failed data write, reads of the same 64 KB block fail
  `hammer2_chain_testcheck` (K1b stress, inode 1037 off 0x74A000 in block
  0x740000). A failed write leaves the chain's check code not matching the media.
  This is an error-path bug in hammer2_compress_and_write/hammer2_write_block,
  separate from the allocation failure.

## Options

A. UPC: sleepable VA (recommended; this diff, k1-backing-waitva.diff).
   `uvm_pc_backing_alloc_flags(size, owner, UVM_PC_BACKING_WAITVA)` uses
   kd_nowait, which sleeps on the map lock but never waits for VA. The page
   daemon and reclaim workers keep kd_trylock. The old entry point is
   unchanged, so ffs_cg behaves exactly as before. HAMMER2 passes WAITVA for
   DIOs, volume headers and the staging pool. After this, a failure means a
   real shortage of pages or kernel VA.
   To confirm (Chris): no kernel_map lock holder waits for a HAMMER2 DIO,
   page or backing lock, or for the page daemon. km_alloc allocates its
   pages before taking the map lock, so none should.

B. HAMMER2: treat ENOMEM as transient. Do not latch `write_error` for ENOMEM;
   return a retryable error to UPC's pageout so the pages stay dirty and are
   retried; in `hammer2_io_load`, loop over cleanup/retry for callers that are
   not paging threads. This is needed anyway for real memory shortage (also
   after A), but it is more invasive (errors cross XOP, chain and wref paths),
   and paging threads cannot sleep for memory while holding a DIO lock.

C. Both. A removes the spurious failures; B makes the remaining real
   ones recoverable. Proposed order: A now (small, testable in K1d), B
   with Chris.

## CBMC (extend regress/sys/cbmc/hammer2/dio on claude/project-thread-ec18xj)

Add to dio_model/dio_explore:
- a "map holder" actor that takes and releases the kernel_map lock
  nondeterministically and takes no DIO lock (the claim to confirm in A);
- A_LOAD calls a model of uvm_pc_backing_alloc_flags: with WAITVA in a
  non-paging actor it blocks while the map lock is held; otherwise
  (trylock) it fails when the map lock is held; independently it fails
  nondeterministically with `nomem` (real shortage), bounded per run;
- one actor marked as a paging thread (trylock path).
Properties:
- P1 (fix A): in a non-paging actor, a load failure implies nomem
  (fails on the current code: mutant = kd_trylock everywhere);
- P2: no deadlock among {map lock, dio->lock, page_lock, hash spin};
- P3: the existing invariants (refs, iofree_count, idle => no pages, no
  free of a referenced or failed DIO) still hold on every failure path;
- P4 (fix B, later): a nomem failure never sets the latched write error,
  and the block's dirty state survives for retry.
