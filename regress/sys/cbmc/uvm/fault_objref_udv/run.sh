#!/bin/sh
# Run uvm/fault_objref_udv on the tree, on the tree with
# ../fault_objref/patch.diff (a reference to the entry's object held
# across the pgo_fault and lower fault branches), on the mutants of the
# patch in ../fault_objref and on two mutants of uvm_device.c here
# (with the patched uvm_fault.c), and check the results.  Exit status 0
# if all are as expected.  The patch run uses a copy of the target with
# anchors that only the patch reaches (R's own udv_detach).
# usage: sh run.sh [name ...]	(from anywhere inside the tree; names:
#				tree patch nodetach noref early late
#				latefault nohold noinc; default all)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
M=$C/uvm/fault_objref
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/fix" "$tmp/nohold" "$tmp/noinc" "$tmp/tgt"
cp "$top/sys/uvm/uvm_fault.c" "$tmp/fix/"
# The tree has the patch (uvm_fault.c 1.176): "patch" runs the tree's
# file, "tree" runs it with the patch reversed (the file before 1.176).
mkdir "$tmp/orig"
cp "$tmp/fix/uvm_fault.c" "$tmp/orig/"
(cd "$tmp/orig" && patch -s -R -p1 uvm_fault.c < "$M/patch.diff") || exit 2
# the mutants of uvm_device.c run with the patched uvm_fault.c
for m in nohold noinc; do
	cp "$tmp/fix/uvm_fault.c" "$T/mutant_$m/uvm_device.c" "$tmp/$m/"
done
# target copy for the patch run: the anchors of the code only the patch
# runs (the tree's uvm_fault() never calls udv_detach itself)
cp "$T"/harness.c "$T"/sources "$T"/keep "$T"/nobody "$T"/opts \
    "$T"/replace "$T"/included "$T"/config "$T"/must_reach "$T"/fptargets \
    "$T"/expect "$tmp/tgt/"
cat >> "$tmp/tgt/must_reach" <<'EOA'
uvm_fault.c:uobj->pgops->pgo_reference(uobj);
uvm_fault.c:uobj->pgops->pgo_detach(uobj);
uvm_device.c:udv->u_flags |= UVM_DEVICE_WANTED;
uvm_device.c:msleep_nsec(udv, &udv_lock, PVM | PNORELOCK, "udv_detach",
uvm_device.c:goto again;
uvm_device.c:LIST_REMOVE(udv, u_list);
EOA
rc=0
want=${*:-tree patch nodetach noref early late latefault nohold noinc}

# check <name> <target> <override dir or ""> <expected RESULT> <assertion that must fail>
check()
{
	case " $want " in *" $1 "*) ;; *) return;; esac
	out=$tmp/$1.out
	if [ -n "$3" ]; then
		CBMC_NO_COVER=$([ "$4" = VERIFIED ] || echo 1) \
		    CBMC_OVERRIDE_DIR=$3 sh "$C/cbmc.sh" "$2" > "$out" 2>&1
	else
		CBMC_NO_COVER=$([ "$4" = VERIFIED ] || echo 1) \
		    sh "$C/cbmc.sh" "$2" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	if [ "$got" = "$4" ] && { [ -z "$5" ] || grep -q "$5: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${5:+ ($5)}"
		sed -n 's/^PHASE/	PHASE/p' "$out"
	else
		echo "FAIL $1: $got"
		grep FAILURE "$out" | sed 's/^/	/'
		rc=1
	fi
}

# The assertion names are those of the failing property in the output.
check tree "$T" "$tmp/orig" VERIFIED
check patch "$tmp/tgt" "$tmp/fix" VERIFIED
check nodetach "$T" "$M/mutant_nodetach" VIOLATED 'count equals the holders'
check noref "$T" "$M/mutant_noref" VIOLATED 'deallocated dynamic object in uobj->vmobjlock'
check early "$T" "$M/mutant_early" VIOLATED 'pgo_detach with nothing locked'
# mutant_late takes the reference after uvm_fault_lower only: with a pgo_fault
# pager it takes none, as mutant_noref
check late "$T" "$M/mutant_late" VIOLATED 'deallocated dynamic object in uobj->pgops'
# the reference after the pgo_fault call
check latefault "$T" "$T/mutant_latefault" VIOLATED 'pgo_reference by a holder'
check nohold "$T" "$tmp/nohold" VIOLATED 'deallocated dynamic object in a_u->u_obj.vmobjlock->rwl_owner'
check noinc "$T" "$tmp/noinc" VIOLATED 'object freed when the last holder goes'
exit $rc
