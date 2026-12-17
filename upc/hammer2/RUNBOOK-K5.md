# K5: K4 reruns with the harness fixed, GH pressure with room, ENOSPC

No new kernels: AH4, GH4, AH4i from K4. Harness changes only.

## What K4 showed (summary-K4.txt, f88357f09)

| run | result |
|---|---|
| fsx2big x2, fsx (AH4) | pass, no KASAN. RB_SCAN fix now has 17 KASAN runs without a report (K3, K3b, K4), and has been delivered (claude/hammer2-cbmc-fixes 9dac72344) |
| pressure AH4, inject-pressure AH4i | memhog-W PASS, guest fsck_hammer2 clean, no testcheck, no `Bad HAMMER2_CHECK`, no `writeback error`. AH4i recovered from 40329 injected failures. The K3b corruption is gone |
| all K4 runs | every `k4:` line is error 12 (ENOMEM), all in upclogical (write-behind). K3b's unexplained `writeback error 5` did not occur |
| inject-stress AH4i | only growwrite partialsrc (O1, same mismatch at off 53718 as K3/K3b, FFS behaves the same) |
| pressure GH4 | ENOSPC 55 s in, see below |

### Why AH4 / AH4i / GH4 pressure said FAIL: the STALL tag

None of the three had a fault. upcrun counted its own stall capture as one:
the `--stall-ddb` capture prints `Stopped at` and `ddb{`, both in FAULT_RE.
The stalls themselves were false:
- AH4i: the out-of-swap killer took the ps sampler (`UVM: pid ... (sh)
  (ps) (tr) killed` at the start), leaving only the hb loop, which prints
  every 30 s, against a 30 s stall limit. All four CPUs were running
  hammer2_write / pageout in the capture.
- AH4, GH4, AH4i STALL 3: the epilogue. h2stop kills the bulkfree loop
  while it is in `sleep $H2_BULKFREE`; the subshell only exits when the
  sleep ends, so the final umount waited up to 30 s (37 s of silence
  after `h2 mounted`). The capture shows every CPU idle.

`k5-harness.diff` (apply to upc/tests, patch -p1 from the repo root):
- upcrun.py: HB_RE also accepts the HAMMER2 sampler lines (`UPC hh:mm:ss
  h2 ...`, every 10 s). Inside a capture that ended with `STALL n:
  continued`, ddb prompts and trace lines are not checked against
  FAULT_RE (other console lines there still are: the guest can keep
  running while the capture waits for ddb, 3 min in AH4i). Each such
  stall prints `STALL n (continued, not a fault): <why>` in the .txt. A
  stall that never continues still ends as UPCRUN HANG. Checked against
  the three K4 pressure logs: the stall blocks are found and no fault
  remains.
- fs-hammer2.sh h2stop: `pkill -x -P <loop> sleep` before the kill.

### GH4 disk full

8 GB disk, bulkfree every 30 s, 4 writers rewriting 768 MB. GH4 (no KASAN)
wrote about 8 GB in the first 55 s. A bulkfree pass moves an unreferenced
block to "staged" and only the next pass frees it (`transition->staged`
in the pass statistics), so a block freed by copy-on-write needs two
passes (~80 s here) before it can be reused. The disk ran out first. After
the ENOSPC the guest fsck_hammer2 was clean and the umount succeeded, so
this is test sizing, not damage. K5 gives GH 16 GB and a pass every 10 s,
and adds a deliberate ENOSPC run.

### Syncer reserve-1 failure

One line in AH4: `uvm_pagealloc failed ... free 0 ... thread update
reserve 1`, at 13:24:55, one second before the out-of-swap killer took
memhog. With fix B the syncer, the pagedaemon and the reclaim workers may
take pages down to free 0 (in_pagedaemon(1) skips both reserve checks in
uvm_pmr_getpages), so at free 0 nothing is left for any of them. The
ENOMEM took the retry path: no error latched, no data damage, memhog-W
passed. Nothing to fix unless a reserve-1 failure shows up with free
above 0 (that would mean the reserve was not applied) or with a
consequence. The K5 diag now records the lowest `free` per key.

## Steps

    patch -p1 < upc/hammer2/k5-harness.diff     # upc/tests: upcrun.py, suites/fs-hammer2.sh
    tests/batch-K5.sh

Optional growfs step (newfs stale header fix, unrun since K3): apply
`k3-newfs-stalehdr.diff` to the guest's /usr/src (sbin/newfs_hammer2),
restage it into guest-h2.raw and rerun h2setup as in the K1 setup, then
`tests/batch-K5.sh growfs`. Skip it if restaging is inconvenient.

| step | kernel | expect |
|---|---|---|
| pressure-AH x2 | AH4 | PASS. STALL lines may still appear (now marked continued, not a fault) |
| pressure-GH x2 | GH4, 16 GB, bulkfree 10 s | PASS, no ENOSPC. Also the first full-length GH run with the K4 undo |
| inject-pressure | AH4i | PASS as in K4 |
| enospc-GH | GH4, 4 GB, no bulkfree | memhog-W FAIL with `pwrite: No space left on device` (by design); umount without -f, guest fsck_hammer2 after umount clean, no testcheck, no `Bad HAMMER2_CHECK` |
| growfs (optional) | AH4 + fixed newfs | v1 and v2 pass with H2_ZAP_HDRS=0 |

Push at once on a testcheck line, a `Bad HAMMER2_CHECK`, a content FAIL
other than the ENOSPC run's, a reserve-1 diag entry with min_free above 0,
or a KASAN report.

If pressure-AH x2, pressure-GH x2 and inject-pressure pass, fix B goes to
the delivery branch: k3-backing-pagereserve-wait.diff (UPC part) and the
HAMMER2 ENOMEM series (k3-h2-enomem-retry.diff, k3b-h2-enomem-paths.diff,
k4-h2-write-undo.diff).
