#!/bin/sh
# Run uvm/fault_objref_check on the tree, on the tree with
# ../fault_objref/patch.diff, on the mutants of the patch in
# ../fault_objref and ../fault_objref_real, on the mutant of the
# patched tree there that leaves the relock check, and on the three
# mutants of the patched uvm_fault_check and uvmfault_lookup here, and
# check the results.  Exit status 0 if all are as expected.
# usage: sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
M=$C/uvm/fault_objref
R=$C/uvm/fault_objref_real
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/fix" "$tmp/relock"
cp "$top/sys/uvm/uvm_fault.c" "$tmp/fix/"
# The tree has the patch (uvm_fault.c 1.176): "patch" runs the tree's
# file, "tree" runs it with the patch reversed (the file before 1.176).
mkdir "$tmp/orig"
cp "$tmp/fix/uvm_fault.c" "$tmp/orig/"
(cd "$tmp/orig" && patch -s -R -p1 uvm_fault.c < "$M/patch.diff") || exit 2
# mutant_relock holds uvm_aobj.c only; it runs with the patched uvm_fault.c
cp "$tmp/fix/uvm_fault.c" "$R/mutant_relock/uvm_aobj.c" "$tmp/relock/"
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
check nodetach "$M/mutant_nodetach" VIOLATED 'object freed when the last holder goes'
check noref "$M/mutant_noref" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
check early "$M/mutant_early" VIOLATED 'pgo_detach with nothing locked'
check late "$M/mutant_late" VIOLATED 'pgo_reference by a holder'
check ioleak "$R/mutant_ioleak" VIOLATED 'uvm_fault returns with nothing locked'
check relock "$tmp/relock" VIOLATED 'pagelookup with the object locked'
check eacces "$T/mutant_eacces" VIOLATED 'uvm_fault returns with nothing locked'
check lookupfail "$T/mutant_lookupfail" VIOLATED 'uvm_fault returns with nothing locked'
check mapv "$T/mutant_mapv" VIOLATED 'pmap_enter with the map and the object locked'
exit $rc
