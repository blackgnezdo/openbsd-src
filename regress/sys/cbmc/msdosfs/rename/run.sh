#!/bin/sh
# Run msdosfs/rename on the tree and with patch.diff (msdosfs_rename
# clears DE_RENAME at "out" only when it set it), each with the source
# name's disappearance (ENOENT on the relookup) and without it
# (SRC_ENOENT 0), and on two mutants of the patch; then with fix.diff
# on top (vfs_relookup's error path consumes the directory reference
# msdosfs_rename hands it: give it one), with the source name vanishing
# and with target lookup errors (RELOOKUP_EIO 1), and on two mutants of
# the fix; check the results.
# Exit status 0 if all are as expected.
# usage: sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/fix" "$tmp/noclear" "$tmp/inverted" "$tmp/noent" "$tmp/eio" \
    "$tmp/both" "$tmp/novref" "$tmp/novrele"
cp "$top/sys/msdosfs/msdosfs_vnops.c" "$tmp/fix/"
(cd "$tmp/fix" && patch -s -p3 msdosfs_vnops.c < "$T/patch.diff") || exit 2
# the patch without the clear, and with the condition inverted
sed '/^	if (doingdirectory)$/{N;s/\n		ip->de_flag &= ~DE_RENAME;$/\n		;/;}' \
    "$tmp/fix/msdosfs_vnops.c" > "$tmp/noclear/msdosfs_vnops.c"
sed 's/^	if (doingdirectory)$/	if (!doingdirectory)/' \
    "$tmp/fix/msdosfs_vnops.c" > "$tmp/inverted/msdosfs_vnops.c"
cp "$tmp/fix/msdosfs_vnops.c" "$tmp/both/"
(cd "$tmp/both" && patch -s -p3 msdosfs_vnops.c < "$T/fix.diff") || exit 2
# the fix without the source side's vref, and without its vrele
awk '/^	vref\(fdvp\);$/ && !d { d = 1; next } { print }' \
    "$tmp/both/msdosfs_vnops.c" > "$tmp/novref/msdosfs_vnops.c"
sed 's/^	if (vfs_relookup(fdvp, &fvp, fcnp) == 0)$/	if (vfs_relookup(fdvp, \&fvp, fcnp) == 0 \&\& 0)/' \
    "$tmp/both/msdosfs_vnops.c" > "$tmp/novrele/msdosfs_vnops.c"
for m in noclear inverted; do
	cmp -s "$tmp/fix/msdosfs_vnops.c" "$tmp/$m/msdosfs_vnops.c" && exit 2
done
for m in novref novrele; do
	cmp -s "$tmp/both/msdosfs_vnops.c" "$tmp/$m/msdosfs_vnops.c" && exit 2
done
# target copies with SRC_ENOENT 0, and with RELOOKUP_EIO 1
for d in noent eio; do
	for f in "$T"/*; do [ -f "$f" ] && cp "$f" "$tmp/$d/"; done
done
{ echo '#define SRC_ENOENT	0'; cat "$T/harness.c"; } > "$tmp/noent/harness.c"
# (the source name stays, so a failure there is the target side's)
{ echo '#define RELOOKUP_EIO	1'; echo '#define SRC_ENOENT	0'
    cat "$T/harness.c"; } > "$tmp/eio/harness.c"
rc=0

# check <name> <target> <override dir or ""> <expected RESULT>
#     <assertion that must fail or ""> <assertion that must not fail or "">
check()
{
	out=$tmp/$1.out
	if [ -n "$3" ]; then
		CBMC_NO_COVER=$([ "$4" = VERIFIED ] || echo 1) \
		    CBMC_OVERRIDE_DIR=$3 sh "$C/cbmc.sh" "$2" > "$out" 2>&1
	else
		CBMC_NO_COVER=1 sh "$C/cbmc.sh" "$2" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	if [ "$got" = "$4" ] &&
	    { [ -z "$5" ] || grep -q "$5: FAILURE" "$out"; } &&
	    { [ -z "$6" ] || ! grep -q "$6: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${5:+ ($5)}${6:+ (not: $6)}"
	else
		echo "FAIL $1: $got"
		grep FAILURE "$out" | sed 's/^/	/'
		rc=1
	fi
}

uaf='deallocated dynamic object in ip->de_flag'
check tree "$T" "" VIOLATED "$uaf"
check tree_noent "$tmp/noent" "" VIOLATED "$uaf"
check patch "$T" "$tmp/fix" VIOLATED 'vrele of a vnode with references' "$uaf"
check patch_noent "$tmp/noent" "$tmp/fix" VERIFIED
check noclear "$tmp/noent" "$tmp/noclear" VIOLATED \
    'DE_RENAME cleared when the directory rename ends'
check inverted "$tmp/noent" "$tmp/inverted" VIOLATED "$uaf"
under='vrele of a vnode with references'
check patch_eio "$tmp/eio" "$tmp/fix" VIOLATED "$under"
check both "$T" "$tmp/both" VERIFIED
check both_eio "$tmp/eio" "$tmp/both" VERIFIED
check novref "$T" "$tmp/novref" VIOLATED "$under"
check novrele "$T" "$tmp/novrele" VIOLATED 'references balanced'
exit $rc
