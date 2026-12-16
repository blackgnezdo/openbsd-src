# K3: page shortage during HAMMER2 writeback (fix B)

## What K1d showed

Fix A removed the kernel_map trylock failures. Under pressure-2G a real page
shortage remains:

    upc_backing_alloc: uvm_pagealloc failed (n=1) size 65536 free 65
        freemin 15813 reserve_kernel 64
    hammer2_compress_and_write: block I/O error 12
    -> writeback error 5 -> umount EIO -> umount -f -> fs empty

Two independent defects turn one failed allocation into data loss:

1. **UPC side.** `uvm_pc_backing_alloc*()` calls `uvm_pagealloc(..., 0)`.
   Without `UVM_PGA_USERESERVE`, `uvm_pmr_getpages()` fails at
   `free <= reserve_kernel + count` for every caller, including the page
   daemon and reclaim workers (65 <= 64 + 1 above). A HAMMER2 pageout must
   allocate a 64 KB DIO to clean a page, so the threads that free memory
   are refused the reserve that exists for them. FFS never hit this because
   ffs_cg uses the backing only as an optional cache.

2. **HAMMER2 side.** ENOMEM is treated as a media error and latched:
   - `hammer2_errno_to_error(ENOMEM)` returns `HAMMER2_ERROR_EIO`;
   - `hammer2_upc_io()` returns EIO, so UPC records a writeback error and
     cleans the pages instead of keeping them dirty (UPC's contract: EAGAIN
     = refused, page stays dirty, not an error, `uvm_pc_io.c:82`);
   - `hammer2_xop_strategy_write()` latches it in `pmp->write_error`
     (and every wsync), which makes every later fsync/umount fail EIO;
   - `hammer2_block_io()` passes it to `hammer2_wref_complete()`, and
     `wsync->error` is never cleared.

   `HAMMER2_ERROR_EAGAIN` cannot be reused for this: it already means
   "retry this loop now" inside HAMMER2 (`hammer2_freemap.c:242`), which
   would spin under a shortage.

## Candidates

- **U alone** (paging threads may use the reserve): makes the K1d failure
  unlikely but not impossible (several reclaim workers can drain it, and
  writeback from fsync/sync(2)/umount in ordinary threads still gets no
  reserve). Any remaining failure is still latched and loses data.
- **H alone** (ENOMEM keeps pages dirty, nothing latched): no data loss,
  but the page daemon can retry the same HAMMER2 pages without progress
  while free stays under reserve_kernel, because the threads that would
  clean them can never allocate.
- **Waiting for memory inside HAMMER2** (sleep in `hammer2_io_alloc_pages`
  until pages are free): rejected for the same reason as O3's HOLD
  variant. The pageout holds `ip->upc_lock`, chain locks and the DIO lock
  while the thread that would free memory may need them.

## Recommendation: U + H together (one fix, two diffs)

`k3-backing-pagereserve.diff` (U, UPC):
- new flag `UVM_PC_BACKING_PAGERESERVE`: "this backing is needed to finish
  a writeback". When the caller is the page daemon, a reclaim worker or the
  syncer (the threads `in_pagedaemon(1)` already admits to the page daemon
  reserve), the pages are allocated with `UVM_PGA_USERESERVE`. Other
  threads and callers without the flag (ffs_cg's optional cache) are
  unchanged. Same rule as fix4/#1+#4: paging threads use the reserve.
- HAMMER2 passes the flag from `hammer2_io_alloc_pages()`.

`k3-h2-enomem-retry.diff` (H, HAMMER2):
- new `HAMMER2_ERROR_ENOMEM` (0x00010000); `errno_to_error(ENOMEM)` and
  `error_to_errno` round-trip it (EIO/CHECK/BADBREF still take precedence);
- `hammer2_chain_load_data()` and `hammer2_chain_modify()` record
  `HAMMER2_ERROR_ENOMEM` instead of EIO when the DIO fails with ENOMEM
  (`chain->error` is reset on the next successful load);
- `hammer2_xop_strategy_write()` propagates a parent's ENOMEM, and does
  not call `hammer2_pfs_record_error()` for ENOMEM;
- `hammer2_block_io()` completes the wref with 0 for ENOMEM (the data is
  still dirty in UPC; fsync's `uvm_pc_flush()` reports the refusal);
- `hammer2_page_write[v]()` map ENOMEM to EAGAIN so UPC keeps the pages
  dirty and retries. `hammer2_upc_io()` itself is unchanged, so read and
  symlink callers still see ENOMEM.

Not changed: the flush path (`hammer2_flush.c:1228`,
`hammer2_flush_header`) still latches any error, ENOMEM included. Whether a
failed flush leaves its chains MODIFIED/UPDATE for the next sync has not
been checked, so latching stays the safe default there.

## Open item for Chris (H2): failed data write after copy-on-write

In `hammer2_compress_and_write()` / `hammer2_write_block()` the data chain
is modified (new `data_off`, MODIFIED, often INITIAL) before
`hammer2_io_newnz()` is called. If that fails, `hammer2_chain_setcheck()`
is never called. A flush that runs before the retry commits a bref with
the new offset and the old check code; the block then fails
`hammer2_chain_testcheck()` on read (K1b inode 1037 block 0x740000), and a
crash before the retry leaves it that way on media. With H the retry
normally repairs it at the next pageout, which narrows but does not close
the window. Upstream DragonFly has the same ordering (no ENOMEM there, but
any I/O error hits it). Options: allocate the DIO before modifying the
chain, or undo the bref (KEEPDATA-style restore) on failure.
K3's injection kernel is meant to show whether the window is hit in
practice (look for testcheck lines).

## P4 spec (CBMC, extends dio_model on claude/project-thread-ec18xj)

Model: one 64 KB block with states {clean, dirty, writing}, a per-PFS
`write_error`, a wsync error, the free-page counter with `reserve_kernel`
and `reserve_pagedaemon`, and N concurrent writeback threads, each either
a paging thread (page daemon/reclaim worker/syncer) or an ordinary thread.
`backing_alloc` nondeterministically fails only when the uvm_pmr_getpages
rule says it may: `free <= reserve_kernel + count` without USERESERVE,
`free <= reserve_pagedaemon + count` for non-paging threads, `free < count`
otherwise.

- **P4a (no latch on shortage):** if every failure in a run is an
  allocation failure, `write_error == 0` and `wsync.error == 0` at the end.
- **P4b (no lost data):** after a writeback attempt fails with ENOMEM, the
  block is dirty (UPC got EAGAIN) until a later attempt succeeds; it never
  becomes clean without a successful device write.
- **P4c (paging progress):** a paging thread with PAGERESERVE succeeds
  whenever `free > count`; an ordinary thread is unchanged (fails at
  `free <= reserve_kernel + count`).
- **P4d (reserve bound, expected to FAIL without a cap):** with K paging
  threads each allocating up to D DIOs per pageout, `free` never reaches
  0. This shows the limit of U: the reserve is not partitioned, so K*D*16
  pages must fit in reserve_kernel (64 pages here). Report the smallest
  K, D that break it.
- **P4e (H2 window, expected to FAIL):** with a flush interleaved between
  a failed write and its retry, the committed bref's check matches the
  block contents. Expected counterexample = the open item above.
