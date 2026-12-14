(Superseded by README-fix4.txt; race.c, the mutants and copies_*.c now
target fix4.diff.  The results below are for commit b0be11c62.)

O3 fault-wait fix (fix3.diff = upc-fault-wait.diff, fix2 + fix3) under CBMC 6.8.0

Files
  extract.sh, mk-copies.sh  verbatim copies of the policy functions from
                            sys/uvm (copies_tree.c), from sys/uvm with
                            fix3.diff (copies_fix.c, copies_flag.c), and
                            from each mutant-*.diff on top (mut/, ignored).
                            Rerun mk-copies.sh after a change to either
                            side; `git diff .` then shows drift.
  model3.c, run3.sh         fault side: every memory retry path of a fault
  race.c, run-race.sh       fix3's reserve flag: who gets freed pages
  model.c, model2.c         earlier rounds (fix.diff, fix2.diff)

model3.c: proved for the diff (run3.sh, under a minute)
  Code: uvmpd_fault_small, uvm_reclaim_fault_expired, uvm_reclaim_wait,
  uvmpd_reclaim_wait (whole, including the waiter counts around msleep),
  uvm_fault_anon_retry, uvm_fault_pmap_retry, uvm_fault_amap_retry.
  Environment chooses every counter on every read (free, pdfreed, scan
  rounds, worker status, expected pages, resident size, swap state) and
  which retry path each call takes; msleep returns 0 or EWOULDBLOCK.
  E (exhaustion) = swap full on every check, >= 3 scan rounds between
  calls, pmap failures are ENOMEM (not EBUSY).  Free memory is arbitrary
  on every read (-DLOWFREE also proves it with free <= reserve_kernel+1).
  -DINDUCT runs one call from an arbitrary state (any waits, phase,
  rounds, snapshots), so these hold for any number of calls:
    STEP     under E, every retry returns ENOMEM or adds one to waits
    COUNT    no retry adds more than one
    EXPIRE   under E, a call starting at waits >= 40 (large) or >= 160
             (small, resident < npages/8) returns ENOMEM
    EARLY    under E, a small process gets ENOMEM only from EXPIRE
    SWAP     no ENOMEM from a call whose last swap check found room
    BALANCE  every return path leaves uvmpd_fault_waiters,
             uvmpd_reclaim_waiters and uvm_wait_counter unchanged; each
             update is one atomic op, so on any interleaving the count
             equals the faults inside msleep
  Hence: under E a large process's fault fails on its 41st counted retry
  at the latest, a small one's on its 161st, and a small process outlives
  a large one that started faulting no later and retries at least as
  often (VICTIM, also checked directly for 8 rounds).
  Not vacuous: the tree (-DTREE) fails EXPIRE, EARLY and STEP; each mutant
  fails its property (amap/pmap/anon: the check removed from one retry
  path -> STEP, EXPIRE; balance: decrement dropped -> BALANCE; small:
  `&& !small` dropped -> EARLY, VICTIM).  -DALLOW_EBUSY fails STEP: the
  5 ms flt_pmbusy wait is not counted (it waits for a busy pmap, not
  memory).

Wait paths from uvm_fault() that sleep for memory
  counted, model3   uvm_fault_anon_retry (flt_noram3, uvm_anwait),
                    uvm_fault_pmap_retry (flt_pmfail1/2), uvm_fault_amap_retry
                    (flt_noamap)
  not counted       uvmfault_anonget flt_noram1 (swap-in page), uvm_fault_check
                    fltamapcopy: uvm_wait with no timeout and no limit; the
                    same code is in master's uvm_fault.c
  not counted       file-backed faults through uvm_pc (upc_page, upc_pmap,
                    upcprot): uvm_wait, no limit; UPC code the diff leaves
  not counted       the pagedaemon's own faults (uvm_wait, 125 ms)
  The bound above is for faults whose memory waits are all counted ones.
  A process whose fault waits in an uncounted path does not advance its
  count; VICTIM then depends on which process is in which path.

race.c: fix3 (run-race.sh, seconds; 12 and 16 events)
  uvm_pc_alloc_reserve_flag() verbatim; the admission test of
  uvm_pmr_getpages() for one page; events: reclaim frees a page, a page
  cache allocation, fault F starts waiting / wakes / refaults and retries
  with flags 0, (-DKALLOC) another UVM_PGA_USERESERVE user.
    RSV   a page cache allocation takes no page with free <= reserve_kernel
          + 1 while F sleeps.  Holds for the diff when the flag read is
          atomic with the allocation.  Fails in the tree.  Fails with
          -DRACY when F's increment lands between the page cache's flag
          read and its allocation (the flag is read without fpageq).
    RSV_INFAULT  ... nor between F's wakeup and its retry.  Fails: F
          decrements right after msleep returns, and any page free wakes
          F (it sleeps on &uvmexp.free, which uvm_pmr_freepages wakes) as
          it wakes page-cache threads in uvm_wait; until F's retry the
          count is 0 and the page cache may use the reserve again.
    PROG  once free >= reserve_kernel + 1 while F waits and reclaim frees a
          page, F's retry right after the free gets it.  Fails for the
          diff through the RSV_INFAULT window; fails in the tree; fails
          with -DKALLOC (kernel allocations still use the reserve).
    -DHOLD (a variant, not the diff: F stays counted from its first wait
          until its allocation succeeds) proves RSV, RSV_INFAULT and PROG
          without -DRACY; the start race remains with -DRACY.
  Not modelled: scheduling and wakeup order (who runs first after a
  free), more than one fault, multi-page window allocations, time.

Time: each wait ends after 125 ms or at the next wakeup on &uvmexp.free,
so the limits are counts of wakeups.  40 waits take at most about 5 s
plus refault time; with frequent page frees they can take less.

Bounded runs (run3.sh bounded) repeat LIVE_H directly over 41 and 40
rounds and the tree over 45; expected: 41 VERIFIED, 40 and the tree fail
LIVE_H.  They are slow (tens of minutes each) and add nothing the
inductive run does not prove.
