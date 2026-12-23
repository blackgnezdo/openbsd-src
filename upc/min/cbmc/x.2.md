id: x.2
target: regress/sys/cbmc/ffs/x_2_checkrange_initedi
patched: VERIFIED  (1s, anchors reached)
prepatch: VIOLATED  failed: "accepted inode is initialized" (`< ino`)
overcorrect: VIOLATED  failed: "UFS2 initialized inode accepted" (`<= ino + 1`)
property: ffs_checkrange returns 0 only for ROOTINO <= ino < ncg * ipg and, on UFS2, ino - cg * ipg < cg_initediblk of the cg read; it accepts every in-range initialized inode.
reach: an NFS client presents a file handle whose ino is the first uninitialized inode of a UFS2 cylinder group (cg * ipg + cg_initediblk, cg_initediblk < ipg); nfsd -> VFS_FHTOVP -> ffs_fhtovp. The pre-fix check let it through to ffs_vget, which reads an inode block that was never written by newfs or ffs_nodealloccg. ufs_fhtovp then rejects it only if the stale di_mode is 0 or di_gen differs from the handle's.
model: bread replaced (arbitrary cg content, nondet EIO); ncg 1..4, ipg 1..1024.
not_covered: larger geometry; cg_initediblk > ipg for the acceptance property only; nonzero fs_cgoffset; real buffer cache; ffs_vget/ufs_fhtovp after the check (the reach paragraph is from code reading).
