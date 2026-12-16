# K1: first HAMMER2 KASAN batch

HAMMER2-complete.diff (here) is DragonFly HAMMER2 rewritten on UPC: no buffer
cache. Every device block lives in a `uvm_pc_backing` group (before this, only
ffs_cg.c used that API), and file pages are written back by HAMMER2's own
pageout ops. Each dirty page run costs a 64 KB read, decompress, merge,
compress and copy-on-write, done in UPC's reclaim worker, which allocates as
it goes. So K1 aims at the UPC paths HAMMER2 leans on hardest.

Checked in the cloud container (no guest runs there):
- The diff applies with no fuzz to 455d0c2370c8 + UPC-complete.diff, and still
  does after upc-fault-wait-1+4.diff. It touches no file that #1+#4 touches.
- All sys/hammer2/*.c pass clang 18 -fsyntax-only (amd64, -D_KERNEL
  -DMULTIPROCESSOR -DUPC -DHAMMER2 -DDIAGNOSTIC). The only warnings are
  -Waddress-of-packed-member. This was not a real kernel build.
- HAMMER2 builds only with `option UPC`. The diff adds `option HAMMER2` to
  sys/conf/GENERIC.

## Steps on the test host (from ~/upc-kasan/upc, as for O3e)

1. Tree (T14 = 586588753903, the O3e #1+#4 tree):

       tests/h2prep.sh 586588753903          # prints TH=...

2. Kernels, with the same confs as AO5 and GU5:

       tests/buildk.sh AH1 <TH> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
       tests/buildk.sh GH1 <TH> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)
       nm ~/upck/kern/AH1/bsd | grep -q hammer2_vfsops || echo "AH1: no HAMMER2"

3. A separate guest image, so the usual one is left alone:

       cp ~/upck/guest.raw ~/upck/guest-h2.raw
       tests/stage-image.py ~/upck/src-h2 ~/upck/guest-h2.raw
       tests/stage-image-h2.py ~/upck/src-h2 ~/upck/guest-h2.raw
       tests/upcrun.py --guest ~/upck/guest-h2.raw AH1 h2setup logs/K1-h2setup.log

   h2setup must show `built sbin/newfs_hammer2`, `mount_hammer2`,
   `fsck_hammer2`, `hammer2` and `END rc=0`. If sbin/sysctl does not build,
   the run continues without the HAMMER2 counters.

4. Run: `tests/batch-K1.sh` (all steps, about 5 h), or name steps, in this
   order: `smoke fsx churn pressure stress fsx2`. Results go to
   `logs/summary-K1.txt` and logs/K1-*. Push them to claude/upc-kasan-tests
   as before. If smoke fails, stop and push.

## Steps, and why this order

| step | what | aimed at |
|---|---|---|
| smoke | newfs, files of 0..1 MB across 512 B (embedded) and 64 KB, always_compress, remount, fsck_hammer2 | gate |
| fsx | fsx -f/-R -W/default on h2 and h2c (LZ4 every block), 4 in parallel | pageout read-modify-write, the embedded-to-block-table switch, resize_begin/commit |
| churn | fsstress plus cold readers, vfs.hammer2.dio_limit=16, memhog -H, no swap; 2G and 768M | uvm_pc_backing reclaim: hold returns NULL, then free, realloc and re-read |
| pressure | the O3e load with the four writers on HAMMER2 (AH1 768M/2G/swap-2G, GH1 768M/2G) | O3: does #1+#4 still make progress when pageout itself needs memory? |
| stress | warmread, growwrite, redirty, redirty_x, truncmap | UPC data-integrity programs on a new filesystem |
| fsx2 | the sync, reopen and big cells | the remaining fsx coverage |

Every HAMMER2 run uses `--no-fsck`, because the host fsck is fsck_ffs. The guest
runs `fsck_hammer2 -n` in each remount instead. HAMMER2 reuses freed blocks
only after `hammer2 bulkfree`, so the suites run it every 60 s (H2_BULKFREE)
and the pressure runs get an 8 GB disk.

## Reading summary-K1.txt

- Any `panic:`, `KASAN:`, `witness:`/`lock order reversal`, `UPCRUN HANG` or
  `STALL`: push it at once. These are the early-feedback items for Chris.
- `fails=N`: a FAIL line from a check (content mismatch, fsck_hammer2, fsx).
- pressure: compare with O3e-AO5-* and O3e-GU5-* (FFS writers). `victim=hog`
  and `OK memhog W` is the FFS result. A stall or late kill only on HAMMER2
  points at pageout that needs memory. `h2wq_max` shows the largest number of
  threads seen asleep on each wait channel: `h2block` is the 6-slot staging
  pool, `h2pages`/`h2io` the device-block locks, `h2pmp_tr` transactions.
- `h2 bulkfree rc=` other than 0, or a FAIL from memhog -W with ENOSPC: the disk
  filled. Rerun that cell with `--disk 16384` before reading it as a bug.
