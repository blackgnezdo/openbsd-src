#!/bin/sh
# Build the patched ext2fs_vnops.c and its mutant from the tree and run
# the target on them.  Expected, and exit status 0 if so:
#  1. the patched file: VERIFIED;
#  2. the mutant "async" (the update before ext2fs_direnter does not
#     wait): VIOLATED on the two "order: ... before its name"
#     assertions only;
#  3. the patched file with ORDER_DATA defined in the harness:
#     VIOLATED on "order: a block's contents are on disk before the
#     inode that points at it" only.  The patch does not have this
#     property; the tree before it does not fail that assertion.
# usage: sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/fix" "$tmp/async"
src=$top/sys/ufs/ext2fs/ext2fs_vnops.c
python3 "$T/mkp9fix.py" "$src" "$tmp/fix/ext2fs_vnops.c" || exit 2
python3 "$T/mkp9fix.py" "$src" "$tmp/async/ext2fs_vnops.c" async || exit 2
sh "$T/check_copies.sh" > "$tmp/copies" || { cat "$tmp/copies"; exit 2; }
rc=0
CBMC_OVERRIDE_DIR=$tmp/fix sh "$C/cbmc.sh" "$T" > "$tmp/fix.out" 2>&1
tail -1 "$tmp/fix.out"
grep -qx 'RESULT: VERIFIED' "$tmp/fix.out" || rc=1
CBMC_NO_COVER=1 CBMC_OVERRIDE_DIR=$tmp/async sh "$C/cbmc.sh" "$T" \
    > "$tmp/async.out" 2>&1
grep 'FAILURE' "$tmp/async.out"
tail -1 "$tmp/async.out"
grep -qx 'RESULT: VIOLATED' "$tmp/async.out" || rc=1
[ "$(grep -c 'FAILURE' "$tmp/async.out")" = \
    "$(grep -c 'order: .*before its name: FAILURE' "$tmp/async.out")" ] ||
    rc=1

# cbmc.sh has no way to pass -D to a harness: a copy with the macro
mkdir "$tmp/od"
cp "$T"/* "$tmp/od/"
{ echo '#define ORDER_DATA'; cat "$T/harness.c"; } > "$tmp/od/harness.c"
CBMC_NO_COVER=1 CBMC_OVERRIDE_DIR=$tmp/fix sh "$C/cbmc.sh" "$tmp/od" \
    > "$tmp/od.out" 2>&1
grep 'FAILURE' "$tmp/od.out"
tail -1 "$tmp/od.out"
grep -qx 'RESULT: VIOLATED' "$tmp/od.out" || rc=1
[ "$(grep -c 'FAILURE' "$tmp/od.out")" = 1 ] &&
    grep -q "order: a block's contents .*FAILURE" "$tmp/od.out" || rc=1
exit $rc
