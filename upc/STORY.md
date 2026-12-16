# UPC under test: what we have learned so far (2026-12-16)

One place to read the whole campaign. FINDINGS.md has the detail for each
item, logs/summary-*.txt the raw results. Everything below ran in vmd guests
on home, under KASAN_SYZKALLER (KASAN + WITNESS + kcov + option UPC) unless
it says GENERIC.MP. KASAN-port changes are kept apart from UPC findings
(section 5).

## 1. Where things stand

- UPC (UPC-complete.diff on 455d0c2370c8) has had five bugs found and fixed
  under test (U1-U5). The fixes pass on KASAN and on GENERIC.MP.
- The one hard open problem was O3: with no swap, faulting threads livelocked
  waiting for pages UPC could not free. Five candidate fixes later, Chris's
  #1+#4 split (upc-fault-wait-1+4.diff) is the leading candidate. On
  GENERIC.MP it behaves like stock in every run. On KASAN with swap on, it
  still kills the hog "out of swap" (3 of 3 runs at 2G), where fix4 did so in
  1 of 3.
- HAMMER2 on UPC (HAMMER2-complete.diff) builds, mounts and passes its smoke
  test and the plain fsx cells. Its first KASAN batch (K1) found one witness
  lock order reversal and a writeback path that loses data under memory
  pressure. KASAN itself has reported nothing on HAMMER2 so far, but the LOR
  stopped most runs early, so coverage is still thin (section 4).
- Branch upc-complete-1+4 (fa7e9cb36e8, home kasan-triage repo, not pushed
  yet): UPC-complete.diff plus #1+#4 only, no KASAN, for anyone who wants the
  fix on the original tree.

## 2. UPC bugs (fixed and verified)

| id | bug | fix | status |
|---|---|---|---|
| U1 | regress/sys/uvm/upc/indirect does not link (stub for ffs_page_flush_end missing) | in order.c | regress only |
| U2 | read-ahead cancel frees a page with PG_WANTED set: DIAGNOSTIC panic | 5510e2f3c | PASS |
| U3 | "vref used where vget required" panic in nfs_inactive | d5184fc21 | PASS |
| U4 | NFS LOGICAL mode: read of a hole past the server's EOF returns EIO | 5131f64b8 | PASS |
| U5 | NFS LOGICAL mode: open(2) returns EAGAIN right after a write | b22ac6ca2 | PASS |

- O4 (NFS stress errors) turned out to be U4 and U5.
- O1 and O2 were closed as stock OpenBSD behaviour: a partial-source
  write(2) returns EFAULT with the copied bytes in the file, and data that
  cannot be written at umount is dropped silently. That happens on every
  kernel, UPC or not. A side finding: stock MFS also zeroes the rest of the
  16K block in the partial-source case, and UPC does not.
- All of these fixes also pass on GENERIC.MP without KASAN (GU).

## 3. O3: the out-of-memory fault wait

The load is memhog -H (an anonymous-memory hog) plus four memhog -W writers
on FFS, with no swap, at 768M and 2G.
- Stock behaviour is to kill the hog within seconds and carry on.
- UPC before any fix: faulting threads slept in the fault path waiting for
  pages that only UPC's own cleaners could free, and the guest stalled for
  minutes.

| fix | what happened |
|---|---|
| fix (4a13c4cfd) | bounded the livelock, but killed the wrong process |
| fix2 (84a5998a8) | swap off now matches stock. Swap on at 2G, the 1828 MB hog fills the 1G of swap, so that cell became an out-of-swap test |
| fix3 (6e38c8c67) | swap on at 2G still ends in a kill at full swap. The refault-bias experiment showed the bias is not why UPC fills swap fast: forced off, swap fills at the same rate |
| fix4 (332e2b066) | swap off: only the hog killed, +5/+6 s (GU4) and +6/+10 s (AO4). Swap on: GU4 kills nothing; AO4 at 2G killed the hog in 1 of 3 runs |
| #1+#4 (T14 586588753903) | swap off: as fix4 (GU5 +5 s, AO5 +6/+10 s), memhog -W passes as high or higher. Swap on: GU5 kills nothing (4 runs). AO5 at 2G killed the hog 3 of 3, about 27 s in, with swap 85-92% full |

- In every #1+#4 and fix4 run, no faulting thread was seen in the old wait
  states (flt_noram1, fltamapcopy, upc_page). Every upc_page sleeper was a
  writer's write path. No stall, and the WANTDDB trigger never fired.
- Chris's step-4 trigger (a GU5 hang, a kill later than about 15 s, or the
  wrong victim) did not fire, so #2 (T124 e4b66dc0fbe8) was built but not
  run.
- Open question: is the AO5 swap-on kill a real regression against fix4, or
  KASAN's slowdown pushing swap over the edge? GU5 never shows it.

### Swap-fill (GENERIC.MP, why UPC fills swap faster than stock)

- Rounds 1-2: hog-only runs fill swap on both GU (UPC) and GS (stock). With
  writers, GU fills in 14-31 s, against 41-232 s on GS.
- Round 3: vm.filemax=20 holds file pages at 400-500 MB and roughly halves
  the swap/test write ratio. 40 changes nothing, and hog-only runs never
  engage it.
- Round 4 normalised by hog work. Both kernels write about 1.5-1.7 KB of
  swap per hog page, and fill after about 650-700K hog pages. GU fills
  sooner only because its hog runs about 6x faster (22K vs 3.7K pages/s with
  writers). It is not swapping harder per unit of work.

## 4. HAMMER2 on UPC: first KASAN batch (K1)

HAMMER2-complete.diff on T14 is DragonFly HAMMER2 with no buffer cache:
- every device block lives in a uvm_pc_backing group;
- file pages are written back by HAMMER2's own pageout ops, with a 64 KB
  read, decompress, merge, compress and copy-on-write per dirty run.

Kernels:
- AH1: KASAN_SYZKALLER from TH 8c65751dfdbe.
- GH1: GENERIC.MP + option UPC from the same tree.
- Both built with 0 warnings and both contain HAMMER2. GH1 needed no extra
  option: it inherits HAMMER2 from GENERIC.

The batch is called K1, but it is not the KASAN-adaptation item K1 in
FINDINGS.md.

### Results so far

- **H1 (test setup, not a kernel bug): newfs_hammer2 overwrote the disk
  label.** On the test disk, which has no MBR, `disklabel -E` started sd1a
  at sector 0. newfs_hammer2 writes its volume header from partition offset
  0, so it overwrote the label in sector 1. Every open of sd1a, rsd1a and
  the label then failed with ENXIO, and the mount failed with
  "VOP_OPEN failed 6".
  - FFS newfs leaves the first 8 KB alone, which is why the FFS suites never
    met this. newfs_hammer2.8 does warn about it.
  - Fixed in the suite: partition a now starts at sector 2048, and
    fsck_hammer2 -n runs right after newfs as a gate.
  - Two small proposals for the port: newfs_hammer2 could refuse a
    partition that covers the label sector, as its man page asks. And a
    write that destroys the label could fail visibly rather than leave the
    disk unconfigured.
- **Smoke passes on 2 GB, 3 GB and 8 GB disks.** It covers newfs; files of 0
  to 1 MB across the 512 B embedded and 64 KB block boundaries; a remount;
  and fsck_hammer2 after newfs and after the remount. There was no KASAN
  report and no LOR.
- **fsx passes on plain h2:** default, flush and nommap, 4 x 20000 ops each.
  There was no KASAN report.
- **H2 (HAMMER2 port): witness lock order reversal, h2vn_lk against h2ip.**
  Witness first records h2ip (inode lock) taken before h2vn_lk (vnode lock),
  then sees h2ip taken while h2vn_lk is held:
  - `open -> namei -> hammer2_lookup -> hammer2_resolve -> hammer2_inode_lock`
    (logs/K1-AH1-fsx.log);
  - `mkdir -> vrele -> hammer2_inactive -> hammer2_inode_lock`
    (logs/K1-AH1-churn-2G.log, K1-AH1-churn-768M.log).

  KASAN_SYZKALLER stops in ddb on it, so it cut short fsx (no h2c cells ran)
  and both churn runs. No deadlock was seen, and whether one is reachable is
  still open.
- **H3 (HAMMER2 on UPC): writeback loses data under the pressure load.**
  This is the O3 load with the writers on HAMMER2, on AH1 at 768M and 2G with
  no swap. Writes fail with error 12, which is ENOMEM:
  ```
  hammer2_chain_load_data: freemap_leaf blockref I/O error 12 at 000000000001000f
  hammer2_freemap_try_alloc: error 1 at data_off 0000000000000010
  hammer2_compress_and_write: block I/O error 12
  upc: /dev/sd1a@DATA dev -1,-1 inode 1024 offset 1245184: writeback error 5
  ```
  - memhog -W then gets EIO from pwrite, umount fails with EIO, and the
    filesystem will not mount again (EIO).
  - At 768M this started within the first second, with about 93K pages
    free. At 2G it started about 85 MB into each writer's file.
  - The likely source is hammer2_io_alloc_pages(), which returns ENOMEM when
    uvm_pc_backing_alloc() fails. hammer2_errno_to_error() maps ENOMEM to
    HAMMER2_ERROR_EIO, so an allocation failure becomes a permanent I/O error
    and a lost write instead of a wait or a retry. This is a hypothesis: it
    has not yet been confirmed with a counter or a probe.
  - It is exactly the path the batch was aimed at: pageout that itself needs
    memory. The 8 GB disk is not the cause, since smoke on 8 GB passes.
  - The "STALL" in these runs is the runner seeing no heartbeat after memhog
    died. ddb showed every CPU idle.
- No KASAN report and no panic in any K1 run so far.
- Not run yet: h2c fsx (LZ4 on every block), stress, fsx2, and anything on
  GH1.

### Next (batch K1b, memory safety first)

- Witness now runs at kern.witness.watch=2 for AH1. It prints each LOR with
  its stack and carries on, so H2 no longer ends the run.
  - New option `upcrun.py --lor-ok` stops a LOR alone from failing the run;
    KASAN, panic, ddb and HANG still fail it.
  - Driver: tests/batch-K1b.sh.
- Order: fsx (h2 and h2c), stress (warmread, growwrite, redirty, redirty_x,
  truncmap), fsx2 (sync, reopen, big). All on 4 GB disks.
- The resource-limited runs (churn, pressure) wait until the memory-safety
  picture is in. H3 is noted for the port in the meantime.

## 5. KASAN adaptation (our port, not UPC)

These are changes our KASAN port needed in order to run UPC, still under
verification by the runtime tests:
- UPC transfer images and NFS retained-write pages are kp_dirty direct
  buffers. They must be marked valid, not redzoned (cb66a549827).
- Negative self-test cases prove UPC's copy path is instrumented
  (upc_copy_oob) and that the fix is needed (upc_image_clean).
- negtest passes 29/29 on every fix kernel through AO4 (not run for AO5).

## 6. Test-harness lessons (cost time once, written down)

- **Sparse checkout.** The kasan-triage source repo on home is a sparse
  checkout (sys only at first; sbin, include and distrib were added for
  HAMMER2). A patch that touches userland needs those paths checked out.
- **Untracked files.** Untracked .orig files in that repo get swept into
  commits by `git add -A`. h2prep.sh now unstages them.
- **zsh and grep on home.** zsh on home aborts on an unmatched glob, and
  OpenBSD grep has no `\|` (use grep -E).
- **Guest image path.** batch-K1.sh expanded `$HOME` for the guest image on
  the wrong machine. It is now single-quoted, so home expands it.
- **Witness default.** KASAN_SYZKALLER's witness default (watch=3) turns the
  first LOR into the end of the run. Use watch=2 when a known LOR would
  otherwise hide everything after it.

## Pointers

- Branch claude/upc-kasan-tests on blackgnezdo/openbsd-src: logs, suites,
  drivers, FINDINGS.md, this file.
- Results by round:
  - O3e: logs/summary-O3e.txt, logs/O3e-*.
  - K1 and K1b: logs/summary-K1.txt, logs/K1-*, logs/K1b-*.
- Trees on home:
  - T14 586588753903 (#1+#4) and T124 e4b66dc0fbe8, both on upck/o3e.
  - TH 8c65751dfdbe (HAMMER2, branch h2k1).
  - upc-complete-1+4 fa7e9cb36e8.
