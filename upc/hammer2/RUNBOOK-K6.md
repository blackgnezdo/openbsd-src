# K6: growfs with the newfs_hammer2 stale-header fix

The K5 growfs step, which needs newfs_hammer2 rebuilt in the guest. Kernel
AH4 (any HAMMER2 kernel works: the fix is userland only).

Background (K2, K3): with stock newfs_hammer2, `newfs_hammer2 -s 1G` on
the 4 GB partition writes header slots only below 1 GB. The v1 filesystem
grown before it left a valid header in the slot at 2 GB, the kernel reads
every slot on the media and mounts the one with the highest mirror_tid,
so the v2 control mounted the stale v1 header (EDOM, testcheck). K3
growfs-dd confirmed it: v2 passes when that slot is zeroed by hand
(H2_ZAP_HDRS=1). `k3-newfs-stalehdr.diff` makes newfs_hammer2 zero every
header slot past the new filesystem that fits on the media.

## Steps

    cd ~/upck/src-h2 && patch -p1 < <repo>/upc/hammer2/k3-newfs-stalehdr.diff
    cd <repo>/upc
    tests/stage-image-h2.py ~/upck/src-h2 ~/upck/guest-h2.raw
    tests/upcrun.py --guest ~/upck/guest-h2.raw AH4 h2setup logs/K6-h2setup.log
    tests/batch-K5.sh growfs          # writes K5-AH4-growfs.* and summary-K5.txt

h2setup must show `built sbin/newfs_hammer2` and `END rc=0`.

| step | expect |
|---|---|
| growfs (H2_ZAP_HDRS=0) | `PASS v1 remount after growfs` and `PASS v2 remount after growfs`, both contents verify, fsck_hammer2 clean |

A v2 failure like K2's (EDOM or testcheck on the control mount) means the
patched newfs_hammer2 is not the one installed, or the fix misses a slot.

The patched newfs_hammer2 stays in guest-h2.raw. Later suites only gain
zeroed slots past a smaller filesystem, which no current suite reads.
