#!/bin/sh
# Builds the override directories the uncache_range_* targets need, from the
# tree and patch/fix.diff (the two commits b6e22099b and a925f1378 against
# the tree before them).  usage: sh mkdirs.sh OUTDIR
# OUTDIR/patched   flat dir: uvm_vnode.c uvm_vnode.h ffs_vnops.c vnode.h (patched)
# OUTDIR/mutants/<name>  same, with one edit (see mkmut.py)
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: mkdirs.sh OUTDIR}
sys=$here/../../../../../../sys
mkdir -p "$out/src/sys"
rm -rf "$out/src"; mkdir -p "$out/src"
for f in sys/vnode.h ufs/ffs/ffs_vnops.c uvm/uvm_vnode.c uvm/uvm_vnode.h; do
	mkdir -p "$out/src/sys/$(dirname $f)"; cp "$sys/$f" "$out/src/sys/$f"
done
mkdir -p "$out/src/sys/sys" "$out/src/sys/ufs/ffs" "$out/src/sys/uvm"
cp "$sys/sys/vnode.h" "$out/src/sys/sys/vnode.h"
(cd "$out/src" && patch -p1 < "$here/fix.diff")
mkdir -p "$out/patched"
cp "$out/src/sys/uvm/uvm_vnode.c" "$out/src/sys/uvm/uvm_vnode.h" \
   "$out/src/sys/ufs/ffs/ffs_vnops.c" "$out/src/sys/sys/vnode.h" "$out/patched/"
echo "made $out/patched"
# then, from regress/sys/cbmc (every run through cbmc.sh):
#   sh uvm/uncache_range_safety/patch/mkdirs.sh /tmp/ur
#   FIXSYS=/tmp/ur/src/sys MUTOUT=/tmp/ur/mutants python3 uvm/uncache_range_safety/patch/mkmut.py
#   CBMC_OVERRIDE_DIR=/tmp/ur/patched sh cbmc.sh uvm/uncache_range_safety        # VERIFIED
#   CBMC_OVERRIDE_DIR=/tmp/ur/patched sh cbmc.sh uvm/uncache_range_stale         # VERIFIED
#   sh cbmc.sh uvm/uncache_range_stale  (tree, CBMC_NO_COVER=1)                   # VIOLATED
#   CBMC_OVERRIDE_DIR=/tmp/ur/patched sh cbmc.sh uvm/uncache_range_selfwrite     # VIOLATED (P3 regress)
#   CBMC_OVERRIDE_DIR=/tmp/ur/patched sh cbmc.sh uvm/uncache_range_pagein        # VIOLATED (P4)
#   mutants: CBMC_NO_COVER=1 CBMC_OVERRIDE_DIR=/tmp/ur/mutants/<name> sh cbmc.sh uvm/<target>
# uncache_range_safety/check_copy.sh checks the verbatim copies (*.inc) against the tree.
