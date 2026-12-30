#!/bin/sh
# Run uvm/fault_objref_cow on the tree and on earlier and fixed versions
# of uvm_fault.c, and check the results.  Exit status 0 if all are as
# expected.  Each run takes several minutes.
#   orig	before both upstream changes (../fault_objref/patch.diff,
#		1.176, and upstream_anfree.diff, 1.175, reversed)
#   patch	with the object reference only (upstream_anfree.diff
#		reversed)
#   tree	the tree: amap_populate still runs after the unlock
#   fix		the tree with fix.diff (amap_populate before the unlock)
#   noderef	mutant of fix: no an_ref-- before uvm_anfree
# usage: sh run.sh [name ...]	(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
M=$C/uvm/fault_objref
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/orig" "$tmp/patch" "$tmp/fix"
for d in orig patch fix; do cp "$top/sys/uvm/uvm_fault.c" "$tmp/$d/"; done
(cd "$tmp/patch" && patch -s -R -p1 uvm_fault.c < "$T/upstream_anfree.diff") ||
    exit 2
(cd "$tmp/orig" && patch -s -R -p1 uvm_fault.c < "$T/upstream_anfree.diff" &&
    patch -s -R -p1 uvm_fault.c < "$M/patch.diff") || exit 2
(cd "$tmp/fix" && patch -s -p1 uvm_fault.c < "$T/fix.diff") || exit 2
cmp -s "$tmp/fix/uvm_fault.c" "$T/mutant_noderef/uvm_fault.c" &&
    { echo "mutant_noderef is the fixed file"; exit 2; }
rc=0

# check <name> <override dir or ""> <expected RESULT> <assertion that must fail>
check()
{
	if [ -n "$only" ] && ! echo " $only " | grep -q " $1 "; then
		return
	fi
	out=$tmp/$1.out
	if [ -n "$2" ]; then
		CBMC_NO_COVER=$([ "$3" = VERIFIED ] || echo 1) \
		    CBMC_OVERRIDE_DIR=$2 sh "$C/cbmc.sh" "$T" > "$out" 2>&1
	else
		CBMC_NO_COVER=1 sh "$C/cbmc.sh" "$T" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	if [ "$got" = "$3" ] && { [ -z "$4" ] || grep -q "$4: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${4:+ ($4)}"
	else
		echo "FAIL $1: $got"
		grep FAILURE "$out" | sed 's/^/	/'
		rc=1
	fi
	grep '^PHASE' "$out" | sed 's/^/	/'
}
only="$*"

check orig "$tmp/orig" VIOLATED 'assertion anon->an_ref == 0'
check patch "$tmp/patch" VIOLATED 'assertion anon->an_ref == 0'
check tree "" VIOLATED 'amap chunk list changed with the amap write-locked'
check fix "$tmp/fix" VERIFIED
check noderef "$T/mutant_noderef" VIOLATED 'assertion anon->an_ref == 0'
exit $rc
