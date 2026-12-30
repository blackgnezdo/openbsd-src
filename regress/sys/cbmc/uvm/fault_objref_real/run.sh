#!/bin/sh
# Run uvm/fault_objref_real on the tree, on the tree with
# ../fault_objref/patch.diff (a reference to the entry's object held
# across the lower fault), on the mutants of the patch in
# ../fault_objref and on two mutants of the patched tree here, and
# check the results; then the lock-discipline check (lockcheck.pl): the
# tree, the patch and the patch's mutants with uvm_fault.c and
# uvm_aobj.c instrumented, each access to state the other threads
# change asserting that R holds what protects it.  Exit status 0 if all
# are as expected.
# usage: sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
M=$C/uvm/fault_objref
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
cp "$tmp/fix/uvm_fault.c" "$T/mutant_relock/uvm_aobj.c" "$tmp/relock/"
# the lock-discipline runs: instrumented sources, and a target copy
# whose anchors are rewritten the same way
L=$T/lockcheck.pl
mkdir "$tmp/ld" "$tmp/ldtree" "$tmp/ldfix" "$tmp/ldreread"
cp "$T"/harness.c "$T"/sources "$T"/keep "$T"/nobody "$T"/opts \
    "$T"/replace "$T"/included "$T"/config "$T"/expect "$tmp/ld/"
perl "$L" < "$T/must_reach" > "$tmp/ld/must_reach" || exit 2
perl "$L" < "$tmp/orig/uvm_fault.c" > "$tmp/ldtree/uvm_fault.c"
perl "$L" < "$tmp/fix/uvm_fault.c" > "$tmp/ldfix/uvm_fault.c"
# the patch, with the detach re-reading the object from the entry after
# uvm_fault_lower unlocked the map
sed 's/^\(	*\)uobj->pgops->pgo_detach(uobj);/\1ufi.entry->object.uvm_obj->pgops->pgo_detach(uobj);/' \
    "$tmp/fix/uvm_fault.c" | perl "$L" > "$tmp/ldreread/uvm_fault.c"
grep -q 'LD_ENTRY(ufi.entry)->object.uvm_obj->pgops->pgo_detach' \
    "$tmp/ldreread/uvm_fault.c" || exit 2
for d in ldtree ldfix ldreread; do
	perl "$L" < "$top/sys/uvm/uvm_aobj.c" > "$tmp/$d/uvm_aobj.c"
done
rc=0

# check <name> <override dir or ""> <expected RESULT> <assertion that must fail>
# (the target is $tgt)
tgt=$T
check()
{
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
}

check tree "$tmp/orig" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
check patch "$tmp/fix" VERIFIED
check nodetach "$M/mutant_nodetach" VIOLATED 'object freed when the last holder goes'
check noref "$M/mutant_noref" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
check early "$M/mutant_early" VIOLATED 'pgo_detach with nothing locked'
check late "$M/mutant_late" VIOLATED 'pgo_reference by a holder'
check ioleak "$T/mutant_ioleak" VIOLATED 'uvm_fault returns with nothing locked'
check relock "$tmp/relock" VIOLATED 'pagelookup with the object locked'
tgt=$tmp/ld
check ldtree "$tmp/ldtree" VIOLATED 'object accessed while R keeps it from being freed'
check ldpatch "$tmp/ldfix" VERIFIED
check ldreread "$tmp/ldreread" VIOLATED 'map entry accessed with the map locked'
exit $rc
