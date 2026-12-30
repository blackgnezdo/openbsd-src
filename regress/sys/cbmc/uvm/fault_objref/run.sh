#!/bin/sh
# Run uvm/fault_objref on the tree, on the tree with patch.diff (a
# reference to the entry's object held across the lower fault) and on
# the mutants of patch.diff, and check the results.  Exit status 0 if
# all are as expected.
# usage: sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/fix"
cp "$top/sys/uvm/uvm_fault.c" "$tmp/fix/"
# The tree has the patch (uvm_fault.c 1.176): "patch" runs the tree's
# file, "tree" runs it with the patch reversed (the file before 1.176).
mkdir "$tmp/orig"
cp "$tmp/fix/uvm_fault.c" "$tmp/orig/"
(cd "$tmp/orig" && patch -s -R -p1 uvm_fault.c < "$T/patch.diff") || exit 2
rc=0

# check <name> <override dir or ""> <expected RESULT> <assertion that must fail>
check()
{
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
}

check tree "$tmp/orig" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
check patch "$tmp/fix" VERIFIED
check nodetach "$T/mutant_nodetach" VIOLATED 'object freed when the last holder goes'
check noref "$T/mutant_noref" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
check early "$T/mutant_early" VIOLATED 'pgo_detach with nothing locked'
check late "$T/mutant_late" VIOLATED 'pgo_reference by a holder'
exit $rc
