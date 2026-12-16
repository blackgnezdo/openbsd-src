# K2: upstream HAMMER2 fixes and the bulkfree EBUSY candidate

Base: h2k1e (TH + fix A k1-backing-waitva.diff + K1c diagnostic), the K1d tree.

## Patches (both `patch -p1`, clean on TH + fix A; clang -fsyntax-only clean)

- `k2-h2fixes.diff`: dd1b4ce8e..08892d241 of claude/project-thread-to4cy9,
  sys/hammer2 only:
  - 7d85c93e4: bounds checks in the LZ4 decoder (CBMC);
  - c58ea9248: hammer2_io_alloc checks the radix before shifting (CBMC);
  - 241533f0c: new indirect blocks stay inside the parent's key range
    (DragonFly c6b1b40a, bug 3353: panics "collision"/"overlapping elements");
  - f99b7e78d: growfs of a version 1 fs no longer sets total_size (DragonFly
    24a9beba, bug 3509: the next mount fails EINVAL);
  - 08892d241: igetv drops the inode lock around getnewvnode() (one source of
    the K1 h2ip -> h2vn_lk LOR). Untested.
- `k2-bulkfree-waitbusy.diff`: candidate for the K1 "ioctl: Device busy".
  The bulkfree ioctl syncs with MNT_WAIT. `hammer2_vfs_sync_pmp` skips
  locked vnodes, retries once after `sched_pause` and then returns EBUSY. With
  any writer active a vnode is nearly always locked, so bulkfree never runs and
  the disk fills. The candidate retries the bulkfree sync for up to ~10 s.
  It keeps the full sync: skipping busy vnodes would be unsafe, because a
  block allocated by a pageout not yet committed could be staged by one pass
  and freed by the next. Plain sync(2)/umount are unchanged.

## Steps

1. Tree and kernels (in ~/s/kasan-triage/.work/src):

       git checkout -b h2k2 h2k1e
       patch -p1 < upc/hammer2/k2-h2fixes.diff
       patch -p1 < upc/hammer2/k2-bulkfree-waitbusy.diff
       git commit -am 'K2: upstream HAMMER2 fixes + bulkfree waitbusy'
       tests/buildk.sh AH2 <h2k2> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
       tests/buildk.sh GH2 <h2k2> $(awk '{print $2}' ~/upck/kern/GU5/COMMIT)

   The guest userland needs no change: newfs/mount/fsck/hammer2 are unchanged.

2. `tests/batch-K2.sh` (all steps), summary in logs/summary-K2.txt:

| step | kernel | expect |
|---|---|---|
| growfs-before | AH1e | v1: `FAIL v1 remount after growfs` (EINVAL); v2 passes |
| growfs | AH2 | both versions remount and verify |
| indirect-before | AH1e | may panic ("collision"/"overlapping elements"); a pass is not proof the bug is absent |
| indirect | AH2 | no panic; fsck clean; file count and sparse blocks verify |
| witness | AH2 | the summary's `lor=` field: is h2ip/h2vn_lk still reported, and from which stack? |
| bulkfree | AH2 | `bulkfree_ok` > 0 while the writers run; disk does not fill; growwrite/redirty verify; no testcheck |
| fsx2big | AH2 | the big cells on a 16 GB disk with bulkfree every 30 s |
| pressure-AH2/GH2 | both | the O3e load with bulkfree working, compare K1d |

Push logs/K2-* and summary-K2.txt as before. Push at once on a panic, KASAN
report, testcheck message or content FAIL in the bulkfree step: a corruption
there would mean bulkfree freed a live block, which matters more than the
EBUSY.

## Not a bug: SIGBUS on mmap write with a full disk

UPC's write-fault path calls VOP_PAGEPREPARE. HAMMER2 returns ENOSPC when
`hammer2_vfs_enospace` says the disk is full. `uvm_pc.c` (~3357) turns
ENOSPC/EDQUOT into EIO, which the machine fault handler delivers as SIGBUS.
That is UPC's design for every filesystem, and the same as page_mkwrite on
Linux. The K1d fsx big failure was the full disk, which comes from the
bulkfree EBUSY.
