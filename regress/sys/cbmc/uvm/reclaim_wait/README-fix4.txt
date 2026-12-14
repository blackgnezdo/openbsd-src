O3 fault-wait fix, round 4 (fix4.diff, cumulative over UPC; fix4-over-fix3.diff)

fix4 closes the holes the fix3 models found (README-fix3.txt, commit
b0be11c62):

1. Wakeup-to-retry window.  A fault stopped counting the moment msleep
   returned, and any page free wakes it, so file I/O got the reserve back
   exactly when pages appeared.  fix4 records the wakeup time and keeps
   the reserve closed to page cache allocations for UVMPD_FAULT_GRACE
   ticks (MAX(2, hz / 50), 20 ms at hz=100) after a fault wakes.  Not the
   "hold until allocated" variant of the fix3 models (-DHOLD): a fault
   that held the count could block on a vnode lock whose holder needs a
   page cache page from the reserve, with nothing to end the wait.
2. Flag/allocation window.  The decision moved into uvm_pmr_getpages()
   under the fpageq lock: page cache windows pass UVM_PGA_USERESERVE |
   UVM_PGA_PCRESERVE, and the allocator drops the reserve for them when
   uvmpd_fault_yield() says a fault sleeps or woke within the grace.  The
   fault's increment, and its decrement with the wakeup time, are under
   the same lock, so the count is [F] and no longer atomic.
3. Uncounted fault waits now go through the counted one:
   - uvmfault_anonget (swap-in, flt_noram1): a fault (ufi != NULL)
     returns UVM_PC_RETRYMEM unlocked; uvm_fault_upper calls
     uvm_fault_anon_retry(flt, 0).  uvm_anon_pagein (ufi NULL) still
     uses uvm_wait.
   - uvm_fault_check amap_copy failure (fltamapcopy): uvm_fault_anon_retry
     (flt, 1).
   - file-backed faults (uvm_pc_fault_cred without UVM_PC_FAULT_WIRE):
     UVM_PC_FAULTMEM makes uvm_pc_getrange_internal return
     UVM_PC_RETRYMEM where it would sleep in uvm_wait("upc_page"), through
     the same unwinding as UVM_PC_NOWAIT; uvm_fault_lower calls
     uvm_fault_anon_retry(flt, 0).
   - "upc_pmap" is unreachable: retry_resources is only ever
     UPC_RESOURCE_MAP, which waits in uvm_pc_map_wait().
   Not changed: kernel-object and other UVM_PGA_USERESERVE allocations
   (the reserve exists for them; refusing it could stall pageout itself),
   wired faults (upcprot, UVM_PC_FAULT_WIRE), the pagedaemon's own faults,
   filesystem metadata windows inside a file fault (VOP_PAGEPREPARE).

Syntax-checked with gcc -fsyntax-only on amd64 headers, with and
without UPC (uvm_pc.c is UPC only); not built.

model3.c / run3.sh: everything in README-fix3.txt holds for fix4
(-DINDUCT: STEP, COUNT, EXPIRE, EARLY, SWAP, BALANCE; tree and the
mutants fail as before; mutants regenerated on fix4).  The new routes in
3 all end in uvm_fault_anon_retry, one of model3's paths; that they do
is by reading.

race.c / run-race.sh: rewritten for fix4 (12 events; -DPROMPT also at 16).
  -DPROMPT (F retries within the grace)  RSV, RSV_INFAULT, PROG hold
  no PROMPT                              PROG fails (a fault slower than
                                         the grace loses the reserve)
  -DTREE                                 RSV, RSV_INFAULT, PROG fail
  -DKALLOC                               PROG fails (kernel users, as
                                         intended)
  mutant-nograce (yield without grace)   RSV_INFAULT, PROG fail
  hz is arbitrary in [1, 10000]; ticks and the previous wakeup arbitrary
  (wrap included).

Not modelled
  - Per-CPU page magazines (__HAVE_UVM_PERCPU, amd64 and others): up to
    2 x 8 pages per CPU go to any uvm_pagealloc caller without the
    admission test, faults and page cache alike; they refill only with
    free > reserve_kernel + 8.  Unchanged by the diff.
  - Scheduling and wakeup order, several faults, multi-page windows.
  - Whether pageout of file pages (the cleaner) ever needs a page cache
    window allocation; if it does, it is denied the reserve while faults
    wait.  Read: uvm_pdaemon.c and uvm_pc_worker.c call no getrange.
