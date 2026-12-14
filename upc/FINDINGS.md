# UPC under KASAN: findings and KASAN adaptation notes

UPC findings: U1 (regress link), U2 (PG_WANTED panic; fix 5510e2f3c
passes), U3 (vref panic in nfs_inactive; fix d5184fc21 passes), O3 (no-swap livelock; attributed at 768M and 2G; fix 4a13c4cfd bounds it but kills the wrong process; fix2 84a5998a8 matches B/C with swap off, see swap-on notes), U4 (NFS LOGICAL hole read EIO; fix 5131f64b8 passes), U5 (NFS LOGICAL open EAGAIN; fix b22ac6ca2 passes). O4 is explained by U4 and U5. O1, O2 closed (stock behaviour). Entries marked "KASAN adaptation" are changes to our
KASAN port needed to run UPC, still being verified by the runtime tests.

## K1 (KASAN adaptation). False positive: UPC transfer images are kp_dirty direct buffers (KASAN adaptation, not a UPC bug)

- Test: `bin/kasan cycle` of A (KASAN_SYZKALLER = KASAN + WITNESS + option UPC),
  first file read during boot (ttyflags). Log: logs/cycle-A-witness.txt.
- Report: `KASAN: invalid read of 4096 bytes at 0xffff80002a1be000`, shadow
  0xfe kmem page redzone, kasan_memcpy <- pmap_copy_pages <- uvm_pc_fill_run
  (uvm_pc.c:2007) <- uvm_pc_getrange_internal <- uvm_pc_read_move <-
  ffs_vop_read_pages <- vn_read.
- Cause: uvm_pc_image_alloc() (uvm_pc_worker.c) takes multi-page backing with
  km_alloc(kp_dirty). The KASAN port redzones kp_dirty backing for allocators
  (malloc/pool) to carve per object; the transfer image is used whole as an
  i/o + copy buffer. Same pattern: nfs_unstable_init()'s nr_data
  (NFS_UNSTABLE_MAXPAGES pages, kp_dirty). All other km_alloc callers UPC adds
  use kp_none/kp_zero (valid).
- Fix (KASAN side, test tree only): kasan_alloc(va, size, size) after both
  allocations under #ifdef KASAN (upck/kasan-upc cb66a549827).
- Attribution: A only (code is option UPC); B and C boot clean.
- New negtest cases: upc_image_clean (positive; must FAIL on the tree without
  the fix, logs/negtest-A-nofix.txt) and upc_copy_oob (negative: a
  pmap_copy_pages() copy out of a too-short malloc buffer must report, proving
  UPC's copy path is instrumented).

## U1 (UPC patch, regress only, minor). regress/sys/uvm/upc/indirect run-order does not link

- `make` in regress/sys/uvm/upc/indirect: extract.sh pulls ffs_sync_data_range()
  out of sys/ufs/ffs/ffs_page_vnops.c, which now calls ffs_page_flush_end()
  (ffs_page_vnops.c:562, defined in ffs_pageio.c:636); order.c has no stub for
  it: `ld: error: undefined symbol: ffs_page_flush_end` (with an
  implicit-declaration warning first).
- Reproduced on home outside the guest:
  `sh extract.sh <tree>/sys > order.inc && cc -I. order.c` on the
  UPC-complete.diff tree (the KASAN delta does not touch sys/ufs).
- Kernel-independent: a test harness out of sync with the code it extracts.
  Fix belongs in order.c (a recording stub returning `end`, or extract the real
  function from ffs_pageio.c).

## U2 (UPC bug). Read-ahead cancel frees a page with PG_WANTED set: DIAGNOSTIC panic

- Test: fsxmatrix on A (KASAN + option UPC), FFS 16k/2k, cell `flush`
  (fsx -f, 4 instances in parallel), right after cells `default` and
  `nommap` passed. Log: logs/A-fsxmatrix.log.
- Panic (no KASAN report before it):
  `Flags: 0x2, will panic now.`
  `panic: kernel diagnostic assertion "(pg[i].pg_flags & PQ_FREE) == 0 && VALID_FLAGS(pg[i].pg_flags)" failed: file "uvm/uvm_pmemrange.c", line 1321`
  trace: uvm_pmr_freepages <- uvm_page_ref_drop <- uvm_pagefree <-
  uvm_pc_read_finish <- uvm_pc_read_worker <- taskq_thread (thread upcread,
  three fsx processes on the other CPUs).
- Cause: flags 0x2 is PG_WANTED. uvm_pc_read_finish(), when a read-ahead job
  is cancelled (ECANCELED from uvm_pc_read_valid) or a page is PG_RELEASED,
  does `if (PG_WANTED) wakeup(pg); uvm_pagefree(pg);`. uvm_pageclean() never
  clears PG_WANTED (not in stock either); uvm_page_unbusy() clears it itself
  before uvm_pagefree() (uvm_page.c:1784). uvm_pc_free() (uvm_pc.c ~410) has
  the same wakeup-then-free sequence.
- Effect: DIAGNOSTIC kernels panic; without DIAGNOSTIC, a page goes onto the
  free list with a stale PG_WANTED.
- Test fix (upck/kasan-upc 6c714fd4503, labelled UPC TEST FIX): clear
  PG_WANTED after the wakeup at both sites.
- Repro (fsxmatrix FSX_FS=ffs16k FSX_CELLS=flush, fresh boot each,
  logs/summary-U2.txt): unfixed A0 panics 3/3 within seconds (Flags: 0x2
  each time); fixed A1 passes 3/3 (fsx, fsstress, cold read-back, host fsck
  clean); B (no option UPC) passes.
- Attribution: UPC only (the read worker exists only with option UPC).

## U3. panic "vref used where vget required" in nfs_inactive (UPC, NFS)

Kernel A (KASAN + option UPC, 461611bfc04), suite nfs, during
regress/sys/ffs/nfs (fstest), at process exit (logs/A-nfs.log):

    panic: vref used where vget required
    vref+0xa7
    uvm_pc_revalidate_begin+0x276
    nfs_invalidate_pages+0xf7
    nfs_inactive+0x157
    VOP_INACTIVE+0x21c
    vrele+0x499
    process_zap+0x22e
    dowait6 / sys_wait4

nfs_inactive() calls nfs_vinvalbuf() for a sillyrenamed file (unlinked while
open). In LOGICAL mode that reaches nfs_invalidate_pages() and
uvm_pc_revalidate_begin(), which does vref(vp) when uo_refs goes 0 -> 1
(sys/uvm/uvm_pc.c, "if (atomic_inc_int_nv(&uobj->uo_refs) == 1) vref(vp)").
Inside VOP_INACTIVE v_usecount is 0, and vref() panics on that. Its comment
says "A temporary reference keeps an existing object valid even if its
reference count had reached zero", which vref cannot do. Minimal repro
(suites/nfssilly.sh): on a loopback NFS mount with vfs.nfs.upcenable=1,
open a file, write 256K, unlink it, close. Runs on A (mode 1 and 0), B, C:
logs/summary-U3.txt.

Repro on A, upcenable=1: panics in case 1 on the first try, at the shell's
close of fd 3 (logs/U3-A-mode1.log):

    exec 3>/mnt/n/silly1; dd if=/dev/zero bs=64k count=4 >&3
    rm /mnt/n/silly1; exec 3>&-

    panic: vref used where vget required
    vref+0xa7 / uvm_pc_revalidate_begin+0x276 / nfs_invalidate_pages+0xf7 /
    nfs_inactive+0x157 / VOP_INACTIVE+0x21c / vrele+0x499 / vn_close+0xa7 /
    vn_closefile / fdrop / closef / syscall

Attribution: A upcenable=1 panics (case 1); B (UPC patch, option off) and
C (stock KASAN) pass both cases (logs/U3-{B,C}-mode1.log). The "mode 0" run
on A also panicked, but it never left LOGICAL mode: the guest's sysctl(8)
predates the UPC headers ("third level name upcenable ... is invalid"). The
suites now set the mode with progs/nfsupc.c (sysctl(2)); a real mode 0 run
on A (vfs.nfs.upcenable: 1 -> 0) passes both cases
(logs/U3-A-mode0-real.log): U3 is LOGICAL mode only.

## U4. NFS LOGICAL mode: read of a hole past the server's EOF returns EIO

Minimal repro (progs/nfshole.c, suites/nfsrw.sh, logs/O4-A-nfshole.log),
loopback NFS on A, 100 fresh files per variant:

    fd = open(f, O_RDWR|O_CREAT|O_TRUNC);
    pwrite(fd, buf, 0x1f000, 0);
    fsync(fd);                              /* server EOF = 0x1f000 */
    pwrite(fd, buf, 0x643b, 0x22437);       /* past EOF: hole 0x1f000-0x22437 */
    pread(fd, got, 4096, 0x20000);          /* inside the hole */

    vfs.nfs.upcenable=1: plain 85/100 EIO, fsync after 1st write 100/100 EIO,
                         fsync after 2nd write 0/100
    vfs.nfs.upcenable=0: 0/100 in every variant (zeros, as expected)

A hole page between the server's EOF and the client's EOF (the extending
write still dirty on the client) reads as EIO instead of zeros. The
"plain" rate depends on how far async writeback has got. This is what
makes fsx fail on its first read across a "WRITE ... HOLE" (fsx -R -W fails
too, so mmap is not needed), and it is consistent with the EIO, EAGAIN,
SIGBUS and SIGSEGV failures of fsx, warmread and redirty in LOGICAL mode
(O4 below). EAGAIN from warmread's pread/fstat is not yet reduced
separately.

## U5. NFS LOGICAL mode: open(2) returns EAGAIN right after a write

Minimal repro (progs/nfsopen.c, logs/O4-A-nfsopen.log), loopback NFS on A,
50 fresh files per row:

    fd = open(f, O_RDWR|O_CREAT|O_TRUNC); pwrite(fd, buf, SIZE, 0);
    fd2 = open(f, O_RDONLY);                /* -> -1 EAGAIN */

    upcenable=1, no fsync: SIZE 512, 4K: 0/50; 64K: 48/50; 256K: 49/50;
                           1M: 46/50 EAGAIN
    upcenable=1, fsync before the second open: 0/50 for every size
    upcenable=0: 0/50 for every size

Likely source (reading, not yet instrumented): nfs_fetch_data_attrs()
(sys/nfs/nfs_vnops.c) makes two GETATTR attempts, discards a reply when
v_attrseq moved by more than the RPC's own +2, and then returns EAGAIN.
Two callers map EAGAIN to EIO (nfs_vnops.c:4143, 4195), the open path does
not. With the just-written data in writeback, the WRITE replies keep
v_attrseq moving, so both attempts fail. warmread's EAGAIN comes from
pread(2) and fstat(2) on its one long-open fd while writer threads write
the same file, so some read and getattr path also passes the EAGAIN to
userland; that path is not reduced yet (nfsrace.c's 4K pread/pwrite race
on one fd did not hit it in 5s). U4's EIO may be the same retry
exhaustion reached through an EAGAIN->EIO caller; not shown.

## O4. NFS stress errors on A (LOGICAL mode only; see note)

Note: as for U3, the "upcenable=0" half of logs/A-nfs.log was still LOGICAL
mode, so both halves are LOGICAL. Real mode 0 and mode 1 reruns are queued
(logs/A-nfs-mode{0,1}.log).

B (UPC patch, option off; stock NFS both passes): fsx x4, warmread rw and
trunc, redirty all PASS with no EIO/EAGAIN/signal (logs/B-nfs.log). B fails
only truncmap shrinkgrow, redirty's cold verify and upc_bench: the
mmap/write coherence gaps stock OpenBSD is expected to show (truncmap and
redirty fail on stock home too). So the EIO/EAGAIN/SIGBUS failures point at
LOGICAL mode.

C (stock KASAN): same as B. fsx x4, warmread rw and trunc and redirty
pass; truncmap shrinkgrow and redirty's cold verify fail as on B (stock
coherence); upc_bench and regress/sys/ffs/nfs pass with no panic
(logs/C-nfs.log).

A, real mode 0 (vfs.nfs.upcenable set to 0 via nfsupc): identical to C.
fsx x4, warmread rw and trunc, redirty, upc_bench and regress/sys/ffs/nfs
pass with no panic; only truncmap shrinkgrow and redirty's cold verify
fail, as on B and C (logs/A-nfs-mode0.log). O4 is LOGICAL mode only.

With upcenable=1 and 0, all 4 fsx instances fail at once (read EIO; two die
of SIGBUS), warmread pread/fstat get EAGAIN, redirty dies of SIGSEGV;
truncmap and upc_bench pass (logs/A-nfs.log). Reruns on B and C queued
(logs/{B,C}-nfs.log).

## Open items (being attributed, not findings yet)

- O1. write(2) from a partly unmapped source: on A, growwrite partialsrc saw
  r=-1 EFAULT with the mapped part of the source already in the file
  (logs/A-stress.log). Stock home behaves the same way (EFAULT, in-file bytes
  changed, file never grows: dofilewritev() keeps EFAULT after a partial
  copy). The intro says a UPC source fault leaves the new block zero-filled
  and dirty with "the file size covers it". partialprobe on C/B/A, FFS and
  MFS: logs/probe-{C,B,A}.log.
  CLOSED, not a UPC bug. FFS: C, B and A are identical: every case returns
  -1 EFAULT, the size never grows (fresh files stay 0 bytes), and the 8192
  copied bytes (the two mapped source pages) land in the file. growwrite
  partialsrc's expectation is wrong for OpenBSD.
  Side finding, stock OpenBSD (C and B, not A): on MFS, a write over
  existing data from a source whose third page is unmapped also replaces
  [57344, 65536) of the existing file with zeros (the rest of the 16K block
  past the copied bytes), and still returns EFAULT: silent loss of bytes
  the write never claimed. A (UPC) changes only the copied bytes.
- O2. Dirty pages that cannot be written at umount: wberr's last step
  unmounted in 1s with rc=0 while the backing mfs was full. Whether the data
  was written, kept, or dropped is unknown. wbumount on C/B/A:
  logs/wbumount-{C,B,A}.log.
  CLOSED, same on C, B and A: dd's write fails after 196608 bytes (backing
  mfs full), umount succeeds in 1s, and after freeing space, fsck and
  remount the file has its 196608-byte size but reads all zeros. The data
  that could not be written is dropped at unmount without an error on
  every kernel; A also logs "upc: /dev/vnd1a ... writeback error 28".
  Stock behaviour, not a UPC change.

## Harness issues fixed along the way (not kernel results)

- zsh glob in the runner; regress suite trusting `make regress` exit status
  (REGRESS_LOG implies REGRESS_FAIL_EARLY=no); fault regex matching the word
  KASAN in a commit subject; fsx -c needs /proc/sys/vm/drop_caches; crash
  journal in /var/tmp, which is /tmp and cleared by rc at boot.

## U2 proposed fix 5510e2f3c (claude/project-thread-ocrp5s): PASS

Tree 53e83b2c79f = 902d0bc8e56 (KASAN on UPC, without 6c714fd4503) +
5510e2f3c + option UPC; kernel AP = KASAN_SYZKALLER (KASAN + WITNESS + kcov).
Code identical to 6c714fd4503 apart from the two comment lines.
Summary: logs/summary-U2fix.txt.

- negtest (KASAN_GATE of the same commit): 29/29 (logs/U2fix-negtest.txt)
- U2 repro, fsxmatrix ffs16k/flush (4x fsx -f, 20000 ops), fresh boot each:
  3/3 PASS, no "Flags: 0x2" (logs/U2fix-repro-{1,2,3}.log). Unfixed A0: 3/3 panic.
- regress/sys/uvm/upc: 5/6, only U1 indirect/run-order (link failure)
  (logs/U2fix-regress.log)
- stress: all pass except growwrite partialsrc = O1, same as fixed A
  (logs/U2fix-stress.log)
- full fsx matrix ffs16k/ffs4k/mfs x 6 cells incl. reopen, fsstress,
  read-back: PASS (logs/U2fix-fsxmatrix.log)
- no KASAN report, no witness warning, host fsck clean on every run.
- O3. Memory pressure, 768M guest, no swap, on A (KASAN + UPC, kernel A1):
  memhog -H plus memhog -W (4 dirty writers, 96M each) started 00:26:18
  guest time with t=600, and never finished. 30+ minutes later the guest
  answered ping, but TCP connections to sshd timed out (no SYN-ACK), the
  console was silent, and vmd was using about 1.3 host CPUs. No panic, no
  KASAN report. ddb could not be entered (ddb.console was 0, and is
  read-only after securelevel 1). The runner now sets ddb.console=1 and on
  a timeout breaks into ddb for ps, uvmexp and every CPU's trace; the
  pressure suite prints a vmstat heartbeat every 30s. Reruns on A, B, C:
  logs/{A-pressure-768M-h,B-pressure-768M,C-pressure-768M}.log (queued).
  2G guest (z=192M): same stall. One heartbeat at 01:26:19 (1627M free)
  then nothing for 60 minutes; ping yes, TCP no. memhog -H takes 90% of
  RAM as anon memory and swap is off, so this may be OpenBSD's general
  no-swap anon exhaustion rather than UPC: B and C decide.
  (logs/A-pressure-2G.log; its ddb break failed: ssh consumed "~#" as its
  own escape. The runner now sends "~~#".)
  768M rerun on A with ddb capture (logs/A-pressure-768M-h.log): a
  livelock, not a deadlock. One heartbeat (434M free) then nothing for 30
  min. ddb: "the kernel did not panic"; show uvmexp: 35 free pages, 64502
  active + 64090 inactive, swpages=0, fault noram=171766657, pagedaemon
  scans=1876089245 deactivate=1805993294 freed=234557 pageouts=235.
  CPU3: uvm_pageout -> uvmpd_scan (pagedaemon spinning).
  CPU1, CPU2: usertrap -> uvm_fault -> uvm_fault_lower -> uvm_reclaim_wait
  -> uvmpd_reclaim_wait (-> uvm_pc_reclaim_status); CPU0 in
  uvm_fault_upper_lookup. One memhog -W thread sleeps on "upc_page"; ntpd
  in "flt_noram".
  Stock uvm_fault returns ENOMEM at once when uvm_swapisfull() (always true
  with no swap: sys/uvm/uvm_fault.c:480,1142,1480,1520 in the base). UPC
  replaces that with uvm_reclaim_wait(), which keeps the fault waiting
  while it sees "progress": any change in uvmexp.pdfreed, free, or
  physical job completions. Hypothesis: the memhog -W writers' file pages
  are cleaned and freed continuously, so pdfreed keeps moving, the anon
  faults never get ENOMEM, and the system livelocks instead of killing the
  hog. B and C runs decide (logs/{B,C}-pressure-768M.log).
  B (UPC patch, option UPC off), same test: about a minute in, "UVM: pid
  98084 (memhog), uid 0 killed: out of swap"; heartbeats every 30s
  throughout; memhog -W 988 passes OK; PASS (logs/B-pressure-768M.log).
  C (stock KASAN), same test: the hog is killed "out of swap", 20
  heartbeats, memhog -W PASS (logs/C-pressure-768M.log).
  Verdict: O3 is a UPC behaviour change (option UPC on A only): under
  anonymous memory exhaustion with no swap, A livelocks in
  uvm_reclaim_wait() where B and C kill the hog.
  2G attribution (tests/queue3.sh, logs/summary-O3.txt, same suite with
  default z=192M, 2400s timeout):
  B: "UVM: pid 80922 (memhog), uid 0 killed: out of swap" about a minute
  in, 20 heartbeats, memhog -W 507 passes, PASS (logs/B-pressure-2G.log).
  C: killed "out of swap", 20 heartbeats, memhog -W 521 passes, PASS
  (logs/C-pressure-2G.log).
  A (kernel A, ddb capture): one heartbeat (1622M free) then nothing for
  40 min; UPCRUN HANG, ddb entered (logs/A-pressure-2G-h.log). "the kernel
  did not panic". show uvmexp: 62 free of 485244 pages, 214547 active +
  213736 inactive, swpages=0, noram=38266253, pagedaemon freed=417100,
  pageouts=172, and scans/anscans/deactivate have wrapped negative
  (more than 2^31 each). show bcstats: no dirty buffers, no pending i/o.
  ps: every user thread (memhog, sh, tail, vmstat, ntpd) sleeps on
  "flt_noram" (ps truncates the wchan; the only UPC sleep with that
  prefix reachable from an anon fault is uvmpd_reclaim_wait()'s 125ms
  msleep with "flt_noram3", from uvm_fault_anon_retry()); pagedaemon is
  the one running thread. CPU0 trace: uvm_pageout -> uvmpd_scan ->
  uvmpd_scan_inactive; CPU1-3 idle. (show all locks: "No such command"
  in this ddb.)
  This matches the 768M capture: the pagedaemon keeps scanning and
  freeing a trickle of pages, pdfreed keeps changing, so
  uvmpd_reclaim_wait() counts that as progress, resets its phase each
  time, never returns ENOMEM, and the faulting threads retry forever.
  Verdict confirmed at both sizes: O3 is specific to option UPC (A);
  B and C kill the hog and pass at 768M and 2G.

## U3, U4, U5 proposed fixes d5184fc21, b22ac6ca2, 5131f64b8: PASS

- Tree 63e8b8ae9be (home ~/upck/src, branch upck/kasan-upc-f345) =
  53e83b2c79f (KASAN UPC tree + U2 fix 5510e2f3c + option UPC) with
  d5184fc2140 (U3), b22ac6ca2fc (U5), 5131f64b89f (U4) cherry-picked from
  claude/project-thread-ocrp5s in that order, all clean. Kernel AF =
  KASAN_SYZKALLER (KASAN + WITNESS + option UPC). Driver
  tests/fixtest-U345.sh, summary logs/summary-U345fix.txt.
- KASAN gate: negtest of the tree 29/29 PASS (logs/U345fix-negtest.txt).
- U3: nfssilly, upcenable=1, 3 fresh boots: PASS 3/3, both cases (write
  256K + unlink while open + close; read + unlink while open + close)
  survive. No "vref used where vget required" (unfixed A panicked every
  time). logs/U3fix-silly-{1,2,3}.log.
- U4: nfshole, 100 files per variant, mode 1: plain, fsync-after-1st,
  fsync-after-2nd all ok=100 EIO=0 wrong-data=0 (unfixed: EIO in 85-94,
  100 and 0 of 100). Mode 0 control: all 100/100.
  logs/U45fix-nfsrw-m{1,0}.log.
- U5: nfsopen, 50 files per size (512, 4K, 64K, 256K, 1M), with and without
  fsync, mode 1: all ok=50, no EAGAIN (unfixed: 46-49/50 EAGAIN at >= 64K).
  warmread rw -j 1 and -j 8 in mode 1 now pass too (the pread/fstat EAGAIN
  path is gone). Mode 0 control: all ok.
- O4 NFS stress (suite nfs: fsx x4, warmread, warmread-trunc, redirty,
  truncmap, remount verifies, upc_bench, regress/sys/ffs/nfs):
  mode 1: every item PASS (logs/U345fix-nfs-m1.log); unfixed A mode 1
  failed fsx x4, warmread, warmread-trunc, redirty (SIGSEGV), redirty-R and
  then panicked (U3) (logs/A-nfs-mode1.log).
  mode 0 control: FAIL only truncmap (shrinkgrow), redirty-R and
  truncmap-R (no model, since truncmap failed): the same three as B, C
  and unfixed A in mode 0 (stock buffer-cache NFS coherence, not UPC).
  regress sys/ffs/nfs PASS in both modes. (logs/U345fix-nfs-m0.log)
- upcenable=0 controls for every UPC-kernel item: U3 nfssilly mode 0 on
  AF, 3 fresh boots: PASS 3/3 (logs/U3fix-silly-m0-{1,2,3}.log); on
  unfixed A, 3 boots: PASS 3/3 (logs/U3-A-mode0-real{,-2,-3}.log): the
  U3 panic needs LOGICAL mode. Every run logs "vfs.nfs.upcenable: 1 -> 0".
  U4/U5 and the stress mode 0 controls are above (AF) and in
  logs/O4-A-nfsopen.log, logs/A-nfs-mode0.log (unfixed A).
- No KASAN report, witness warning or panic in any run; host fsck clean
  after every run.
- O4 is resolved by U3 + U4 + U5 fixes.

## O3 proposed fix (fix.diff of 4a13c4cfd): bounds the livelock, wrong victim

- Tree ea520be89c3 (home ~/upck/src, branch upck/kasan-upc-o3) = AF tree
  63e8b8ae9be + regress/sys/cbmc/uvm/reclaim_wait/fix.diff from 4a13c4cfd
  (claude/project-thread-mqs1lu). The diff has a/ b/ prefixes, so it
  applies with patch -p1 (-p0 fails); all hunks applied clean. Every
  struct uvm_reclaim_state is zeroed (memset in uvm_fault, = { 0 } in
  vfs_vnops.c), so the new resets field starts at 0. Kernel AO =
  KASAN_SYZKALLER (KASAN + WITNESS + option UPC); it compiles with
  -Werror. Driver tests/fixtest-O3.sh, summary logs/summary-O3fix.txt.
- KASAN gate: negtest 29/29 PASS (logs/O3fix-negtest.txt).
- Pressure, no swap, 768M (logs/O3fix-pressure-768M.log): the run ends,
  memhog -W 561 passes, suite PASS. But heartbeats stop for about 5 min
  (10:23:01 -> 10:28:12), the first kill is a bystander ("pid 2775
  (tail) killed: out of swap", from the heartbeat), then memhog. After
  that avm stays at about 390M with about 42M free until the end. B and
  C kill memhog within 30 s, kill nothing else, and drop to 12M avm /
  370M free (logs/{B,C}-pressure-768M.log).
- Pressure, no swap, 2G (logs/O3fix-pressure-2G.log): suite PASS, but
  memhog -H is never killed: it holds 1604 MB to the end of its 600 s
  ("OK memhog H held 1604 MB"). The only kill is a bystander ("pid 94142
  (vmstat) killed: out of swap"). Heartbeats stop for 9 min (10:34:28 ->
  10:43:49, when the hog's timer ends) and memhog -W manages 12 passes
  (B 507, C 521). Unfixed A never recovered (40 min, ddb).
- Verdict: the fix bounds uvmpd_reclaim_wait() so the fault path returns
  ENOMEM again, and the system no longer hangs indefinitely. But the
  ENOMEM lands on whichever small process faults next, not on the hog,
  after stalls of minutes. Stock behaviour (B, C) kills the hog at once.
  Not equivalent to stock yet.
- Swap-on controls (new PR_SWAP=1 in suites/pressure.sh: swapctl -a
  /dev/sd0b, 1G): AO 768M (logs/O3fix-swap-768M.log): nothing killed, hog
  held 676 MB through 11 generations, 20 heartbeats, memhog -W 778
  passes. AO 2G (logs/O3fix-swap-2G.log): nothing killed, hog held
  1828 MB (gen 1), 20 heartbeats, memhog -W 692 passes. Stock C 2G
  (logs/O3ctl-swap-2G-C.log): nothing killed, hog 1828 MB, 20 heartbeats,
  memhog -W 446 passes. No early kills with swap on.
- fsx matrix (logs/O3fix-fsxmatrix.log): 20/20 cells PASS, as for the U2
  fix run.
- stress (logs/O3fix-stress.log): PASS except growwrite partialsrc and
  its -R verify, the same as U2fix-stress (O1, stock behaviour).
- No KASAN report, witness warning or panic in any run; host fsck clean.

## O3 fix2 (fix2.diff of 84a5998a8): swap-off behaviour matches B/C

- Tree ef85642cef4 (home ~/upck/src, branch upck/kasan-upc-o3b) =
  upck/kasan-upc-o3 with the first O3 fix reverted (tree identical to AF
  63e8b8ae9be) + regress/sys/cbmc/uvm/reclaim_wait/fix2.diff from
  84a5998a8 (claude/project-thread-mqs1lu), patch -p1, all hunks clean
  (uvm_extern.h, uvm_fault.c, uvm_pdaemon.c). Kernel AO2 =
  KASAN_SYZKALLER (KASAN + WITNESS + option UPC); compiles with -Werror.
  Driver tests/fixtest-O3b.sh (+ -swap.sh, -swap2.sh), summary
  logs/summary-O3fix2.txt.
- Instrumentation added for these runs: PR_PS=1 in suites/pressure.sh
  samples `ps -axmo pid,rss,wchan,comm` (top RSS + memhog/tail/vmstat/
  sleep), swap use (PR_SWAP) and each new "killed: out of swap" line with
  a timestamp, every 5 s; upcrun.py --stall-ddb 30 breaks into ddb (ps,
  uvmexp, every CPU's trace) and continues the guest if no hb/ps line
  arrives for 30 s. No AO2 run triggered it. PR_M sets the hog size.
- KASAN gate: negtest 29/29 PASS (logs/O3fix2-negtest.txt).
- Swap off, 768M (logs/O3fix2-pressure-768M.log): only memhog -H (pid
  98507) is killed, between 11:44:10 (start) and 11:44:15 (next sample);
  no other kill, samples every 5 s with no gap; memhog -W 1102 passes
  (B 988). PASS as expected.
- Swap off, 2G (logs/O3fix2-pressure-2G.log): only memhog -H (pid 88913)
  is killed, at 11:54:42, 11 s after the start (the hog is still filling
  memory for part of that); 140 samples, max gap 6 s; memhog -W 803
  passes (B 507, C 521). PASS as expected.
- Swap on, 768M (1G sd0b; logs/O3fix2-swap-768M.log): nothing killed, hog
  held 676 MB through 11 generations, memhog -W 721 passes.
- Swap on, 2G, default hog (1828 MB): this load exhausts the 1G of swap,
  so it is an out-of-swap test, not a paging control.
  AO2 run 1 (logs/O3fix2-swap-2G.log): memhog killed 36 s in.
  AO2 r2 (logs/O3fix2-swap-2G-r2.log): swap 99% full at 31 s and stays
  full; memhog survives (held 1828 MB); after 6 min the sampler's `tr`
  (pid 29132) is killed: a bystander.
  AO2 r3 (logs/O3fix2-swap-2G-r3.log): swap 1039160K at 29 s; memhog
  killed then.
  Stock C r2 (logs/O3ctl-swap-2G-C-r2.log): swap fills slowly and is
  full from about 6 min to the end (4 min); nothing killed; memhog -W
  468 passes. (Earlier: AO, first fix, and C: nothing killed.)
- Swap on, 2G, hog -m 1400: AO2 (logs/O3fix2-swap-2G-m1400.log): swap
  full from about 80 s on, nothing killed, hog held 1400 MB through 5
  generations, memhog -W 703 passes. C (logs/O3ctl-swap-2G-m1400-C.log):
  swap rises steadily to 942380K by the end, nothing killed, memhog -W
  483 passes.
- Observation: the UPC kernels page anonymous memory out much faster
  than C under this load (1G of swap in about 30-80 s against about
  6 min on C), so at 2G they reach full swap where C is still filling.
  With swap genuinely full, fix2 delivers ENOMEM after its wait limit:
  usually to the hog, but once (r2) to a small bystander after 6 min.
  Stock C, at full swap for 4 min, killed nothing.
- fsx matrix (logs/O3fix2-fsxmatrix.log): 20/20 cells PASS.
- No KASAN report, witness warning or panic in any run; host fsck clean.

## O3 fix3 (6e38c8c67) and the refault-bias experiment

- AO3: tree 4fd755395e2 (branch upck/kasan-upc-o3c) = AO2 tree ef85642cef4
  + fix3-over-fix2.diff (patch -p1, clean); AF + fix3.diff gives an
  identical tree. AON (debug, not a fix): tree e6c8e5c4cb6 (branch
  upck/kasan-upc-o3nb) = AO2 + experiment-nobias.diff (refault bias
  forced to 0). Both KASAN_SYZKALLER (KASAN + WITNESS + option UPC),
  both compile with -Werror. Driver tests/fixtest-O3c.sh, summary
  logs/summary-O3fix3.txt (its full99= column is a parsing bug; ignore).
- New sampler field: the guest's vmstat predates the bias counter, so
  progs/uvmx.c reads refaultbias, filerefaults, fileevictions and swap
  pages from sysctl vm.uvmexp with the tree's own struct uvmexp
  (progs/uvmexp_upc.h, a renamed copy of sys/uvm/uvmexp.h) and warns if
  the size differs from the kernel's. No run printed a warning.
- KASAN gate: negtest 29/29 PASS (logs/O3fix3-negtest.txt).
- Swap off, 768M (logs/O3fix3-pressure-768M.log): only memhog -H (pid
  36248) killed, 6 s after the start; no stall (max sample gap 18 s,
  from 6 min in while writers ran); memhog -W 779 passes (AO2 1102,
  B 988).
- Swap off, 2G (logs/O3fix3-pressure-2G.log): only memhog -H (pid 38395)
  killed, 10 s after the start; 140 samples, max gap 6 s; memhog -W 836
  passes (AO2 803).
- Swap on, 2G, 1828 MB hog, 3 runs (logs/O3fix3-swap-2G-{1,2,3}.log):
  every run kills memhog (and nothing else) 26-27 s in. Swap at 5 s
  samples, run 1: 259M 536M 820M (kill); run 2: 244M 521M 791M 931M
  (kill); run 3: 222M 505M 792M 828M (kill): about 55 MB/s, so swap
  very likely reaches full between the last sample and the kill.
  memhog -W 784/812/845 passes. Not "nothing killed as on C".
  Bias during the fill: run 1: 0 1 0 1; run 2: 0 0 0 0; run 3: 0 0 1 0
  (3 of 12 samples read 1). After the kill run 1 holds bias=1 with
  swap at 10M for the rest of the run; runs 2 and 3 read 0.
- Nobias experiment, swap on, 2G, 1828 MB hog, once
  (logs/O3nobias-swap-2G.log): bias reads 0 throughout, and swap still
  fills at about 50 MB/s (220M 412M 708M 952M at 5 s samples); memhog
  killed 33 s in, nothing else; memhog -W 823 passes. Stock C took
  about 6 min to fill the same swap (logs/O3ctl-swap-2G-C-r2.log).
- Verdict on the explanation: the refault bias is not what makes the
  UPC kernels fill swap fast. With the bias forced off swap fills at the
  same rate, and on AO3 the bias reads 0 for most of the fill. Some
  other UPC difference pushes anonymous pages out about 10x faster than
  stock under this load.
- fsx matrix on AO3 (logs/O3fix3-fsxmatrix.log): 20/20 cells PASS.
- No KASAN report, witness warning or panic in any run; host fsck clean.

## KASAN off: GENERIC.MP runs (GU = UPC + all fixes, GS = stock)

- Before this, every kernel in the campaign was KASAN (A*, B, C) or
  KASAN_SYZKALLER; nothing had been built or run without KASAN.
- GU = GENERIC.MP + option UPC of the AO3 tree 4fd755395e2 (U2-U5 fixes,
  O3 fix2 + fix3); GS = GENERIC.MP of C's stock tree 2c399693451. Both
  built clean (home ~/upck/bin/buildk.sh, now with EXTRA config lines).
  GU's binary has UPC (upcread etc.) and no KASAN symbols. Driver
  tests/generic.sh, summary logs/summary-generic.txt, logs G-*.
- U2 repro (fsxmatrix ffs16k flush) x3 on GU: PASS, no "Flags: 0x2".
- U3 nfssilly mode 1 x3 and mode 0 x1 on GU: PASS.
- U4/U5 (nfsrw, modes 1 and 0) on GU: PASS (logs/G-nfsrw.log).
- NFS stress mode 1 on GU: PASS (logs/G-nfs-m1.log).
- Pressure, no swap (sampler every 5 s, all max gaps 6 s, no stall):
  GU 768M: only memhog killed, 5 s in, memhog -W 2285 passes.
  GU 2G:   only memhog killed, 5 s in, memhog -W 1402 passes.
  GS 768M: only memhog killed, 6 s in, memhog -W 1362 passes.
  GS 2G:   only memhog killed, 11 s in, memhog -W 684 passes.
  So with KASAN off, UPC + fixes matches stock (and the writers do
  more work).
- Pressure, swap on (1G sd0b), 1828 MB hog, 2G:
  GU: swap full at 21 s (469M 695M 1017M 1048M at 5 s samples), stays
  full, nothing killed, hog held 1828 MB to the end, memhog -W 1082.
  Bias 0 during the fill (8 of 116 samples read 1, all later).
  GS: swap full at 1:49, nothing killed, hog held 1828 MB, memhog -W
  668. (uvmx warns of a struct size mismatch on GS, as expected for a
  kernel without UPC; its bias values there mean nothing.)
  GU 768M swap on: nothing killed, swap peak 704M, memhog -W 2096.
  The UPC kernel still fills swap about 5x faster than stock without
  KASAN (21 s against 109 s; under KASAN it was about 30 s against
  6 min), but at full swap neither kernel kills anything in these runs,
  unlike the KASAN AO2/AO3 runs. The early kills there look like a
  KASAN timing effect on the 5 s wait budget.
- fsx matrix on GU: PASS (21 cells).
- stress: GU fails only growwrite partialsrc and its -R verify (O1, as
  on every UPC kernel). GS (stock, no UPC) fails warmread, growwrite
  (selfsrc EFAULT), redirty, redirty_x and truncmap: the known stock
  limits these tests target (no unified buffer cache; write sourced from
  a mapping of the same file EFAULTs). Stress had never been run on a
  stock kernel before (no C or B stress run).
- No panic in any GENERIC run; host fsck clean.

## Swap-fill observability (non-KASAN, claude/project-thread-qoor9u)

- GU rebuilt = GENERIC.MP + option UPC of 29aec6ccea6 = AO3 tree
  4fd755395e2 + feec09305 (pdfilefreed, pdpolicyskips, pdrelaxed),
  cherry-picked clean; kernel and vmstat build clean (vmstat built
  static on home against the tree's headers, staged per kernel from
  ~/upck/kern/GU/extra). `vmstat -s` on GU shows the three new lines.
  The previous GU is kept as kern/GU-noobs. GS = GENERIC.MP stock
  2c399693451.
- vmlog.c (upc-swapfill/vmlog.c) built in the guest: GU with -DUPC_UVMEXP
  -DUPC_OBS, GS plain. The guest's installed /usr/include/uvm/uvmexp.h
  matches neither kernel (vmlog: "vm.uvmexp size 344, header 408" on GS,
  run SF-GS-1), so each kernel's own tree uvmexp.h is staged and used
  with -I; vmlog's size check then passes on both (GU 36 columns, GS 25).
- The sysctl names are vm.vnodemin / vm.vtextmin (MIB names; stored in
  uvmexp.vnodeminpct / vtextminpct). Run GU-minpct0 logged
  "vm.vnodemin: 10 -> 0", "vm.vtextmin: 5 -> 0" (vm.anonmin=10).
- Suite suites/swapfill.sh (memhog -H 1828 MB + memhog -W 4x192M, 1G swap
  on sd0b, 2G guest): vmlog 1 and memhog RSS every second from just before
  memhog until swap is 99% full. Driver tests/swapfill-run.sh (+ -gs.sh),
  summary logs/summary-swapfill.txt, CSVs logs/swapfill/vmlog-*.csv and
  rss-*.csv, console logs logs/SF-*.log.
- Swap-fill time (memhog start to 99% of 1G swap):
  GS (stock):            148 s
  GU:                     14 s
  GU, vnodemin=vtextmin=0: 14 s
- Over the fill (deltas from the CSVs):
  GS: pgswapout +258971 in 149 s; pdfreed +272898; hog RSS reaches
  929 MB within seconds and stays there; buffer cache 24964 -> 99880
  pages.
  GU: pgswapout +260035 in 14 s; filepages 15770 -> 209281, anonpages
  3068 -> 236245; pdfilefreed +9177 (= filereclaimed) while
  pdpolicyskips +175893 and pdrelaxed +2; hog RSS peaks at 849 MB and
  falls to 511 MB; bias 0 throughout.
  GU minpct0: pdpolicyskips 0, pdfilefreed +215611, yet pgswapout
  +256815 in 14 s; filepages still reach 197058; hog RSS falls from
  998 MB to 396 MB; bias 0.
- Reading: with the class minimums in force the pagedaemon skips file
  pages (175893 skips, 9177 file pages freed) and pages anon out
  instead. Turning the minimums off makes it free 215611 file pages, but
  the writers refill the page cache (about 800 MB of file pages) just as
  fast, and swap still fills in 14 s. Neither the refault bias nor the
  class minimums explain the 10x difference; the size of UPC's file
  cache under the writers (vs about 390 MB of buffer cache on stock) is
  the visible difference.

## Swap-fill round 2: per-disk I/O (GENERIC.MP, no KASAN)

GU = 29aec6ccea6 (AO3 4fd755395e2 + feec09305), GS = stock 2c399693451.
vmlog from a86b61303, run as `vmlog 1 sd0 sd1`: swapctl -l shows
/dev/sd0b as the swap, and mount shows /dev/sd1a on /mnt/t as the test
filesystem. Hog = memhog -H -m 1828 (memhog's default on 2G), 1G swap.
Runs: (a) hog + memhog -W -j 4 -z 192; (b) hog only, -t 120; (c) hog +
memhog -W -j 4 -z 48. Sampling stops at 99% swap full, as in round 1,
so (b) stopped early. No process was killed in any run; all 6 PASS.
Metrics are from `tests/swapfill/sf2stats.py` (logs/swapfill/stats2.txt);
the CSVs are logs/swapfill/vmlog2-*.csv and rss2-*.csv.

Whole run (first to last vmlog row):

| run | fill | swap MB / test MB written | Δpgswapout/Δpdfreed | Δpageins/Δpgswapout | pgswapout/pdpageouts | peak cache |
|---|---|---|---|---|---|---|
| GU-a | 14 s | 1023/3226 = 0.317 | 0.459 | 0.096 | 7.70 | filepages 823 MB |
| GS-a | 131 s | 1017/23688 = 0.043 | 0.949 | 0.558 | 5.08 | bufpages 390 MB |
| GU-b | 21 s | 1025/0 | 1.207 | 0.752 | 9.35 | filepages 58 MB |
| GS-b | 41 s | 1002/0 | 0.949 | 0.853 | 7.77 | bufpages 94 MB |
| GU-c | 31 s | 1007/11924 = 0.084 | 0.937 | 0.674 | 8.04 | filepages 250 MB |
| GS-c | 232 s | 1014/61127 = 0.017 | 0.949 | 0.755 | 8.09 | bufpages 286 MB |

At the point where sd1 has 768 MB written (3–5 s in for a and c; the end
of the run for b). memhog RSS is matched by elapsed time, to about ±1 s:

| run | +s | swpginuse | file cache | memhog RSS | swap/test written |
|---|---|---|---|---|---|
| GU-a | 5 | 165 MB | filepages 151 MB | 706 MB | 151/769 = 0.197 |
| GS-a | 4 | 15 MB | bufpages 363 MB | 934 MB | 27/769 = 0.035 |
| GU-b | 22 (end) | 1023 MB | filepages 56 MB | 925 MB | — |
| GS-b | 42 (end) | 1001 MB | bufpages 94 MB | 1130 MB | — |
| GU-c | 3 | 0 | filepages 250 MB | 1126 MB | 0/953 |
| GS-c | 4 | 0 | bufpages 286 MB | 1243 MB | 0/860 |

Reading:
- The hog alone fills 1G of swap on both kernels, in 21 s on GU and
  41 s on GS. So the writers change the rate, not whether swap fills.
- The test-disk write rates are similar: GU-a 215 MB/s, GS-a 181 MB/s.
  Per byte written to the test disk, though, GU writes about 7× more to
  swap at -z 192 (0.317 vs 0.043) and about 5× more at -z 48 (0.084 vs
  0.017).
- In GU-a, swap-outs are about half of the pages freed (0.459), against
  0.95 on GS. GU frees many file pages and still swaps. Readback of
  swapped pages is low on GU-a (0.096 against 0.558): the run is too
  short for the hog to touch its pages again.
- Pages per pageout operation are similar on both kernels (about 5–9),
  so clustering is not the difference.
- The 768 MB point arrives before swapping starts in (c), so the
  whole-run ratios are the useful ones there.

## Swap-fill round 3: vm.filemax (GENERIC.MP, no KASAN)

GU rebuilt from ba78f7309e6 = 29aec6ccea6 + a86b61303 + 2bb417f99, on
branch upck/kasan-upc-o3c-fm. The kernel builds clean. The static
sysctl(8) and vmstat from that tree build clean too (sysctl.c has one
-Wvisibility warning for `struct netstack` in in_pcb.h, from the tree's
headers). a86b61303 needed one resolution: upc-swapfill/vmlog.c did not
exist on AO3 (its parent 0875b28abbf is not there), so the commit's full
file was kept. The previous GU is kept as kern/GU-obs.

sysctl check, made with the tree's sysctl. `vm.filemax` reads 0 and
accepts 20. 101 is refused with "sysctl: vm.filemax: Invalid argument"
and the value stays 20. sysctl(8) still exits 0 after that refusal, and
my check also required a non-zero exit, so SF3-GU-fm20-a is marked FAIL
for that reason only. The kernel did refuse 101.

Runs use vmlog 1 sd0 sd1 (swap on /dev/sd0b, test filesystem on
/dev/sd1a), hog 1828 MB and 1G swap. No process was killed. CSVs:
logs/swapfill/vmlog3-*.csv and rss3-*.csv; stats: logs/swapfill/stats3.txt.

| run | swap/test MB written | Δpgswapout/Δpdfreed | Δpageins/Δpgswapout | peak filepages | memhog RSS peak/last | Δpdpolicyskips | Δpdrelaxed | fill |
|---|---|---|---|---|---|---|---|---|
| GS-a (r2) | 1017/23688 = 0.043 | 0.949 | 0.558 | (bufpages 390 MB) | 1140/928 MB | — | — | 131 s |
| GU-a (r2) | 1023/3226 = 0.317 | 0.459 | 0.096 | 823 MB | 1153/342 MB | 561001 | 6 | 14 s |
| GU filemax=20 | 956/5649 = 0.169 | 0.128 | 0.397 | 700 MB | 1254/953 MB | 37594448 | 12 | 22 s |
| GU filemax=40 | 1003/3321 = 0.302 | 0.682 | 0.105 | 823 MB | 856/536 MB | 2982235 | 12 | 12 s |
| GS-b (r2) hog only | 1002/0 | 0.949 | 0.853 | (bufpages 94 MB) | 1156/1130 MB | — | — | 41 s |
| GU-b (r2) hog only | 1025/0 | 1.207 | 0.752 | 58 MB | 1716/925 MB | 3393355 | 2 | 21 s |
| GU filemax=20 hog only | 1025/0 | 1.090 | 0.816 | 58 MB | 1712/1028 MB | 1568262 | 2 | 23 s |

Reading:
- filemax=20 bounds the file cache after the first fill. It peaks at
  700 MB at +2 s, before memory runs short, then holds at 400–500 MB
  (vnode+vtext; 20% of 2 GB is about 406 MB). Without it (GU-a) the
  file cache climbs back to 823 MB. Swap per byte written to the test
  disk halves (0.317 → 0.169), most freed pages are now file pages
  (Δpgswapout/Δpdfreed 0.128), memhog keeps 953 MB, and swap fills in
  22 s instead of 14 s. That is still 4× GS's ratio, and the fill is
  still 6× faster than GS.
- The cost is scanning. pdpolicyskips grows from 0.56 M to 37.6 M,
  about 1.7 M a second once the cache is at the cap. The pagedaemon
  walks anon pages it is not allowed to take.
- filemax=40 (about 812 MB) is above where the cache settles anyway, so
  it changes nothing: 0.302, 12 s.
- Hog only: file pages stay at 58 MB, below the 20% cap, so filemax
  never engages and the run matches GU-b (23 s against 21 s).

## Swap-fill round 4: normalised by hog work (GENERIC.MP, no KASAN)

memhog -H now counts every page it touches: each page written at mmap,
and each page verified and rewritten in a pass. A separate thread prints
"HOGPAGES <epoch> <count>" once a second, so the count keeps ticking
while the hog is stuck in a fault. The swapfill suite captures these
lines as logs/swapfill/hogpages4-*.txt, next to rss4-*.csv and
vmlog4-*.csv. Stats: tests/swapfill/sf4stats.py → logs/swapfill/stats4.txt.
The hog count is taken at the epoch the sampler stopped (swap 99% full).

GU = ba78f7309e6 with vm.filemax=0; GS = stock. vmlog 1 sd0 sd1, hog
1828 MB, 1G swap. All 4 runs PASS, and nothing was killed.

The vm.filemax refusal check now ignores sysctl's exit status. On GU it
reads 0, accepts 20, and for 101 prints "sysctl: vm.filemax: Invalid
argument" with the value still 20. It is reset to 0 before the run.

| run | hog pages to fill | swap bytes / hog page | Δpageins / hog page | Δpgswapout/Δpdfreed | Δ(pgswapout−pdfreed) / hog page | fill | hog pages/s |
|---|---|---|---|---|---|---|---|
| GU-b hog only | 705265 (2755 MB) | 1524 | 0.337 | 1.205 | 0.076 | 22 s | 32 K |
| GS-b hog only | 681031 (2660 MB) | 1544 | 0.320 | 1.506 | 0.201 | 29 s | 23 K |
| GU-c -z 48 | 648207 (2532 MB) | 1661 | 0.279 | 0.992 | −0.003 | 29 s | 22 K |
| GS-c -z 48 | 662961 (2590 MB) | 1613 | 0.295 | 0.949 | −0.021 | 181 s | 3.7 K |

Reading:
- Per page of hog work, the two kernels are nearly the same. Swap fills
  after about 650–700 K hog pages (2.5–2.75 GB touched) on both. Swap
  written per hog page is about 1500–1650 bytes on both, and readback
  per hog page is about 0.3 on both.
- So GU's faster fill is the hog getting through its work faster, not
  more swapping for the same work. With the writers, GS lets the hog
  touch about 3.7 K pages a second against about 22 K on GU: GS starves
  the hog while the writers run, and GU does not. Hog only, the rates
  are closer (32 K against 23 K pages a second).
- The earlier per-test-disk-byte ratios (rounds 2–3) partly reflect
  this. On GS the writers get far more done before the hog reaches the
  point where swap is full.
- GS swaps out more than its pagedaemon frees when the hog runs alone
  (1.506 against 1.205 on GU). With the writers both are close to 1.

## O3 fix4 (fix4-over-fix3.diff, 332e2b066): AO4 (KASAN) and GU4 (GENERIC.MP)

Tree c671ed9f11e = AO3 4fd755395e2 + fix4-over-fix3.diff, applied with
patch -p1 (offsets of 1–2 lines, no fuzz). Built twice, both with no
warnings: AO4 = KASAN_SYZKALLER (KASAN + WITNESS + option UPC) and
GU4 = GENERIC.MP + option UPC. Summary: logs/summary-O3fix4.txt; logs:
logs/O3fix4-*.

New sleep-message check. ps(1) cannot show these names: kinfo_proc
carries p_wmesg cut to KI_WMESGLEN − 1 = 7 characters, so flt_noram1 and
flt_noram3 both read "flt_nor". tests/progs/wmesg.c reads each thread's
struct proc through kvm (kern.allowkmem=1, set in the staged
sysctl.conf) and prints the whole p_wmesg. The kernel threads come
from KERN_PROC_KTHREAD; a probe at the start shows names such as
"scheduler" and "pgdaemon" in full.
- Every 5 s the pressure sampler appends `ps -axko pid,rss,wchan,comm`
  to /tmp/psk.log in the guest. It prints a "ps wq" line with the count
  in flt_noram1/fltamapcopy/upc_page (old3), the count in
  flt_noram3/flt_noamap/flt_pmfail1/2 (new), and each thread in a
  flt*/upc_page/uvm_wait sleep.
- If cleaner, update, a upc* taskq, pagedaemon or aiodoned is in
  upc_page while any fault waits, the guest prints WANTDDB. The host
  then breaks into ddb for ps, ps /o, show uvmexp and per-CPU traces, as
  it already did for a stall over 30 s.
- Neither trigger fired in any run.

Results:
- negtest: AO4 29/29 PASS. Not applicable to GU4 (no KASAN).
- U2 repro (fsxmatrix ffs16k/flush), U3 nfssilly mode 1 ×3, and U4/U5
  nfsrw modes 1 and 0: all PASS on both kernels.
- fsx matrix: 18/18 cells PASS on both kernels, fsck clean; the same as
  AO3 and GU.

Swap off. Only memhog -H was killed "out of swap". No heartbeat,
vmstat, tr or memhog -W was killed, and there was no stall. Kill time is
measured from the start of the writers, at the sampler's 5 s
resolution:

| run | killed at | memhog -W passes | AO3/GU passes |
|---|---|---|---|
| GU4 768M | +5 s | 2241 | 2285 (GU) |
| GU4 2G | +6 s | 1370 | 1402 (GU) |
| AO4 768M | +6 s | 1042 | 779 (AO3) |
| AO4 2G | +10 s | 874 | 836 (AO3) |

On AO4 the pass counts are above AO3's. On GU4 they are 2% lower than
GU's: one run each, within run-to-run noise, but not "at least".

Swap on (hog 1828 MB at 2G, 676 MB at 768M):

| run | killed | swap peak | memhog -W passes |
|---|---|---|---|
| GU4 768M | none | 687 MB | 1922 |
| GU4 2G ×3 | none ×3 | full ×3 | 1082 / 1159 / 1121 |
| AO4 768M | none | 687 MB | 779 |
| AO4 2G-1 | none | full | 725 |
| AO4 2G-2 | **memhog -H** at about +31 s (swap at 96% at +27 s) | 980 MB | 828 |
| AO4 2G-3 | none | full | 736 |

AO3 killed memhog -H in all three of these runs, at 26–27 s; AO4 kills
it in one of three, at about the same point. GU4 matches C: nothing
killed. The AO4 kill came with no stall, no WANTDDB and no thread in an
old3 wait.

Sleeps seen in samples (a 5 s sample misses short waits):
- Swap off, both kernels, and every GU4 run: no thread was ever in old3
  or new.
- AO4 swap-on 2G: the hog (the large-RSS memhog) was seen only in
  flt_noram3, never in flt_noram1, fltamapcopy or upc_page. The
  memhog -W writer was seen in upc_page 2 times in run 1 and 3 times in
  run 3. The writer only calls write/pread (no mmap), so that sleep is
  the write(2) path's page cache allocation, which fix4 leaves alone; it
  is not a fault.
- No cleaner, syncer or other kernel thread was ever in upc_page.
