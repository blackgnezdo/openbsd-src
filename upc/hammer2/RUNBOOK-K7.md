# K7: the HAMMER2 lock order reversal h2ip -> h2vn_lk

Every fsx/fsx2big run since K1 prints one witness LOR during fsstress:

     1st h2vn_lk   2nd h2ip   3rd h2vn_lk
    lock order [1] h2ip -> [2] h2vn_lk   (data missing: the new edge)
    lock order [2] h2vn_lk -> [1] h2ip   (lookup -> resolve -> inode_lock)

The igetv patch (08892d241, already in the AH3/AH4 trees: no inode lock
across getnewvnode) did not remove it. witness prints only the stack of
the old order, because witness_debugger(0) dumps nothing, so the
reversing stack was never seen.

## Suspect

The held locks match hammer2_igetv() creating a device node vnode:
igetv holds the new vnode's lock (1st, the RW_NOSLEEP rrw_enter) and the
inode lock (2nd), then hammer2_vinit() calls checkalias(), which does a
blocking vget(LK_EXCLUSIVE) on an existing vnode for the same device
(3rd). fsstress creates its device nodes with the same rdev, so the alias
is another HAMMER2 vnode locked through hammer2_specvops. checkalias()
can also vgonel() an unused alias, whose reclaim takes that inode's lock.
FFS has no separate inode lock, so it does not see this.

## Patches (on h2k4; clang -fsyntax-only clean)

1. `k7-h2-vinit-alias.diff` (fix): hammer2_vinit() reads rdev under
   the inode lock, then drops the inode lock around checkalias()
   (hammer2_mtx_temp_release/restore). The new vnode stays locked, so
   nobody else can use it meanwhile; another igetv of the same inode
   finds ip->vp and waits for the vnode without the inode lock.
2. `k7-witness-stack-diag.diff` (diag only): witness_checkorder() calls
   witness_debugger(1), so with kern.witness.watch=2 a reversal also
   prints the stack that reversed the order.

## Steps

    git checkout -b h2k7d h2k4
    patch -p1 < upc/hammer2/k7-witness-stack-diag.diff
    git commit -am 'K7: witness prints the reversing stack'
    tests/buildk.sh AH7d <h2k7d> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    git checkout -b h2k7 h2k7d
    patch -p1 < upc/hammer2/k7-h2-vinit-alias.diff
    git commit -am 'K7: checkalias without the HAMMER2 inode lock'
    tests/buildk.sh AH7 <h2k7> $(awk '{print $2}' ~/upck/kern/AO5/COMMIT)
    tests/batch-K7.sh

The batch runs without --lor-ok, so a LOR makes the run FAIL; the summary
line carries the lock list and the reversing stack.

| step | kernel | expect |
|---|---|---|
| diag | AH7d | the same LOR, now with a stack through hammer2_igetv -> hammer2_vinit -> checkalias -> vget. Any other stack: the suspect is wrong, push at once |
| fix x3 | AH7 | no lock order reversal, fsx and fsstress PASS |
| fsx2big | AH7 | no LOR, no KASAN (regression on the K2 reproducer) |

If diag shows the checkalias stack and fix x3 + fsx2big are clean, the
igetv patch and this fix go to the delivery branch.
