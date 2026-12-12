#!/bin/sh
# old_uncache.inc must be the tree's uvm_vnp_uncache (git HEAD version of
# sys/uvm/uvm_vnode.c, the "before" of commit b6e22099b) under another name.
# usage: sh check_copy.sh   (from regress/sys/cbmc/uvm/uncache_range_safety)
set -e
here=$(cd "$(dirname "$0")" && pwd)
src=$here/../../../../../sys/uvm/uvm_vnode.c
a=$(awk '/^uvm_vnp_uncache\(/{p=1; print "int"} p{print} p&&/^}/{exit}' "$src" |
    sed 's/^uvm_vnp_uncache(/old_uvm_vnp_uncache(/')
b=$(cat "$here/old_uncache.inc")
[ "$a" = "$b" ] && echo "old_uncache.inc: same as the tree's uvm_vnp_uncache" ||
    { echo "old_uncache.inc: DIFFERS"; exit 1; }
# vn_lock.inc and ufs_lock.inc: verbatim copies of the tree's functions
S=$here/../../../../../sys
a=$(awk '/^vn_lock\(/{p=1; print "int"} p{print} p&&/^}/{exit}' $S/kern/vfs_vnops.c)
[ "$a" = "$(cat "$here/vn_lock.inc")" ] && echo "vn_lock.inc: same as kern/vfs_vnops.c vn_lock" || { echo "vn_lock.inc DIFFERS"; exit 1; }
a=$(awk '/^ufs_lock\(/{p=1; print "int"} p{print} p&&/^}/{exit}' $S/ufs/ufs/ufs_vnops.c)
[ "$a" = "$(cat "$here/ufs_lock.inc")" ] && echo "ufs_lock.inc: same as ufs/ufs/ufs_vnops.c ufs_lock" || { echo "ufs_lock.inc DIFFERS"; exit 1; }
