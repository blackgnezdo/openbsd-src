#!/bin/sh
# Run uvm/fault_objref_cow on the tree, with ../fault_objref/patch.diff,
# with fix.diff (the amap_add failure path of uvm_fault_lower), with
# both, and on mutants of both; check the results.  Exit status 0 if all
# are as expected.  Each run takes several minutes.
# usage: sh run.sh [name ...]	(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
M=$C/uvm/fault_objref
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/patch" "$tmp/fix" "$tmp/both"
for d in patch fix both; do cp "$top/sys/uvm/uvm_fault.c" "$tmp/$d/"; done
(cd "$tmp/patch" && patch -s -p1 uvm_fault.c < "$M/patch.diff") || exit 2
(cd "$tmp/fix" && patch -s -p1 uvm_fault.c < "$T/fix.diff") || exit 2
(cd "$tmp/both" && patch -s -p1 uvm_fault.c < "$M/patch.diff" &&
    patch -s -p1 uvm_fault.c < "$T/fix.diff") || exit 2
cmp -s "$tmp/both/uvm_fault.c" "$T/mutant_noderef/uvm_fault.c" &&
    { echo "mutant_noderef is the fixed file"; exit 2; }
# target copy for the run with both patches: amap_populate's anchor.
# On the tree and with the patch alone uvm_anfree's KASSERT fails on
# every path to it, and the coverage run stops at a failed KASSERT.
mkdir "$tmp/tgt"
for f in "$T"/*; do [ -f "$f" ] && cp "$f" "$tmp/tgt/"; done
echo 'uvm_fault.c:amap_populate(&ufi->entry->aref,' >> "$tmp/tgt/must_reach"
sed "s|\"\.\./fault_objref_real/|\"$C/uvm/fault_objref_real/|" "$T/harness.c" \
    > "$tmp/tgt/harness.c"
grep -q "$C/uvm/fault_objref_real/harness.c" "$tmp/tgt/harness.c" || exit 2
rc=0

# check <name> <override dir or ""> <expected RESULT> <assertion that must fail>
# (the target is $tgt)
tgt=$T
check()
{
	if [ -n "$only" ] && ! echo " $only " | grep -q " $1 "; then
		return
	fi
	out=$tmp/$1.out
	if [ -n "$2" ]; then
		CBMC_NO_COVER=$([ "$3" = VERIFIED ] || echo 1) \
		    CBMC_OVERRIDE_DIR=$2 sh "$C/cbmc.sh" "$tgt" > "$out" 2>&1
	else
		CBMC_NO_COVER=1 sh "$C/cbmc.sh" "$tgt" > "$out" 2>&1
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

check tree "" VIOLATED 'assertion anon->an_ref == 0'
check tree2 "" VIOLATED 'amap chunk list changed with the amap write-locked'
check patch "$tmp/patch" VIOLATED 'assertion anon->an_ref == 0'
check fix "$tmp/fix" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
tgt=$tmp/tgt
check both "$tmp/both" VERIFIED
tgt=$T
check noderef "$T/mutant_noderef" VIOLATED 'assertion anon->an_ref == 0'
check unlockpop "$T/mutant_unlockpop" VIOLATED 'amap chunk list changed with the amap write-locked'
exit $rc
