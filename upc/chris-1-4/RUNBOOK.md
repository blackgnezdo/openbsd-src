# Chris's #1+#4 test (O3e)

Files here:
- `upc-fault-wait-1+4.diff`: #1 + #4 only, `patch -p1` on UPC over 455d0c2370c8
  (UPC-complete.diff applied with `patch -p0`).
- `upc-fault-wait-2-over-1+4.diff`: #2 on top of that.
- `upc-fault-wait-1+2+4.diff`: #1+#2+#4 cumulative (same base as 1+4).
- `upc-fault-wait-fix4.diff`: full fix4 (#1-#4), for the reverse patch in step 1.
- `fixtest-O3e.sh`: the email's load, same harness as fixtest-O3d.sh.

Checked here (no KVM in this container, so no guest runs):
- Both diffs apply with no fuzz on 455d0c2370c8 + UPC-complete.diff.
- 1+2+4 plus the #3 hunks equals fix4 (upc-fault-wait.diff) exactly.
- uvm_pdaemon.c, uvm_fault.c, uvm_pc.c, uvm_page.c, uvm_pmemrange.c pass
  clang 18 -fsyntax-only (amd64, -D_KERNEL -DMULTIPROCESSOR -DUPC
  -DDIAGNOSTIC, -Wall minus a few noisy -Wno flags) with no warnings or
  errors, for 1+4 and 1+2+4, as for the UPC base.
  Not a real kernel build: config/genassym and the KASAN conf were not run.

## Steps on the test host (same place fixtest-O3d.sh ran)

1. Trees, in ~/s/kasan-triage/.work/src, from the fix4 tree c671ed9f11e:

       git checkout -b o3e c671ed9f11e
       patch -R -p1 --dry-run < upc-fault-wait-fix4.diff   # must be clean
       patch -R -p1 < upc-fault-wait-fix4.diff
       patch -p1 < upc-fault-wait-1+4.diff
       git commit -am 'O3e: #1+#4'          # -> T14
       patch -p1 < upc-fault-wait-2-over-1+4.diff
       git commit -am 'O3e: #1+#2+#4'       # -> T124

   If the reverse dry run is not clean, c671ed9f11e's uvm files differ from
   UPC + fix4; then apply fix4-over-fix3's reverse first, or report.

2. Kernels, with the same conf as GU4/AO4 (`cat ~/upck/kern/GU4/COMMIT`):

       tests/buildk.sh GU5 <T14> <GU4 conf>
       tests/buildk.sh AO5 <T14> <AO4 conf>
       tests/buildk.sh GU6 <T124> <GU4 conf>   # only if step 3 needs it

3. Run: `tests/fixtest-O3e.sh GU5 AO5` (about 2.5 h).  Results go to
   `logs/summary-O3e.txt`.
4. If GU5 is not fixed (hang/stall, or swap-off kill later than ~15 s, or
   victim=OTHER), run `tests/fixtest-O3e.sh GU6`.

## Reading the summary

- Fixed: swap off at 768M and 2G -> `victim=hog`, `OK memhog W`, no
  `UPCRUN HANG`/`STALL`.  fix4 reference: hog killed 5 s and 6 s in (GU4).
- The #3 problem (small process killed): `victim=OTHER(...)` or
  `FAIL memhog`.  The writers are also named memhog; victim= picks the
  largest-RSS memhog from the 5 s ps samples as the hog.
- `old3_max` > 0: a fault slept in flt_noram1/fltamapcopy/upc_page, which
  #4 should remove.
- Swap on, 2G: fix4/GU4 killed nothing in 3 runs; AO4 killed the hog in
  1 of 3 at full swap.
