#!/bin/sh
# Run uvm/fault_objref_uvn on the tree, on the tree with
# ../fault_objref/patch.diff (a reference to the entry's object held
# across the lower fault), on the patched tree with WITNESS_INACTIVE 1
# (the fault's own pgo_detach drops the vnode's last use), on the tree
# with it, on the mutants of the patch in ../fault_objref and on four
# mutants of uvm_vnode.c here (with the patched uvm_fault.c), and check
# the results.  Exit status 0 if all are as expected.  The patch run
# uses a copy of the target with anchors that only the patch reaches
# (R's own uvn_reference and uvn_detach).
# usage: sh run.sh [name ...]	(from anywhere inside the tree; names:
#				tree patch witness treewit nodetach noref
#				early late novrele nonio noexit novtext;
#				default all)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
M=$C/uvm/fault_objref
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/fix" "$tmp/tgt" "$tmp/wit"
cp "$top/sys/uvm/uvm_fault.c" "$tmp/fix/"
# The tree has the patch (uvm_fault.c 1.176): "patch" runs the tree's
# file, "tree" runs it with the patch reversed (the file before 1.176).
mkdir "$tmp/orig"
cp "$tmp/fix/uvm_fault.c" "$tmp/orig/"
(cd "$tmp/orig" && patch -s -R -p1 uvm_fault.c < "$M/patch.diff") || exit 2
# the mutants of uvm_vnode.c run with the patched uvm_fault.c
for m in novrele nonio noexit novtext; do
	mkdir "$tmp/$m"
	cp "$tmp/fix/uvm_fault.c" "$T/mutant_$m/uvm_vnode.c" "$tmp/$m/"
done
# target copy for the patch run: the anchors of the code only the patch
# runs (the tree's uvm_fault() never calls uvn_reference or uvn_detach)
cp "$T"/sources "$T"/keep "$T"/nobody "$T"/opts "$T"/replace "$T"/included \
    "$T"/config "$T"/must_reach "$T"/expect "$tmp/tgt/"
cp "$tmp/tgt"/* "$tmp/wit/"
cp "$T/harness.c" "$tmp/tgt/"
cat >> "$tmp/tgt/must_reach" <<'EOA'
uvm_fault.c:uobj->pgops->pgo_reference(uobj);
uvm_fault.c:uobj->pgops->pgo_detach(uobj);
uvm_vnode.c:KASSERT(uobj->uo_refs > 0);
uvm_vnode.c:vp->v_flag &= ~VTEXT;
uvm_vnode.c:uvn_flush(uobj, 0, 0, PGO_DEACTIVATE|PGO_ALLPAGES);
uvm_vnode.c:uvn->u_flags |= UVM_VNODE_DYING;
uvm_vnode.c:(void) uvn_flush(uobj, 0, 0, PGO_CLEANIT|PGO_FREE|PGO_ALLPAGES);
uvm_vnode.c:KASSERT(RBT_EMPTY(uvm_objtree, &uobj->memt));
uvm_vnode.c:vrele(vp);
EOA
# target copy with the witness (the harness's WITNESS_INACTIVE knob on)
printf '#define WITNESS_INACTIVE 1\n#include "%s/harness.c"\n' "$T" \
    > "$tmp/wit/harness.c"
rc=0
want=${*:-tree patch witness treewit nodetach noref early late novrele nonio noexit novtext}

# check <name> <target> <override dir or ""> <expected RESULT> <assertion that
# must fail> [<assertion that must not fail>]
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
	if [ "$got" = "$4" ] && { [ -z "$5" ] || grep -q "$5: FAILURE" "$out"; } \
	    && { [ -z "$6" ] || ! grep -q "$6: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${5:+ ($5)}${6:+ (not $6)}"
		sed -n 's/^PHASE/	PHASE/p' "$out"
	else
		echo "FAIL $1: $got"
		grep FAILURE "$out" | sed 's/^/	/'
		rc=1
	fi
}

# The assertion names are those of the failing property in the output.
# The tree: munmap's detach drops the object while the fault reads it.
check tree "$T" "$tmp/orig" VIOLATED 'vn_lock of a vnode in use'
check patch "$tmp/tgt" "$tmp/fix" VERIFIED
# the witness: the fault's own pgo_detach drops the vnode's last use
check witness "$tmp/wit" "$tmp/fix" VIOLATED "fault drops the vnode's last use"
# the tree never calls uvn_detach from the fault
check treewit "$tmp/wit" "$tmp/orig" VIOLATED 'vn_lock of a vnode in use' \
    "fault drops the vnode's last use"
check nodetach "$T" "$M/mutant_nodetach" VIOLATED 'count equals the holders'
check noref "$T" "$M/mutant_noref" VIOLATED 'detach: count above 0'
check early "$T" "$M/mutant_early" VIOLATED 'pgo_detach with nothing locked'
check late "$T" "$M/mutant_late" VIOLATED 'pgo_reference by a holder'
check novrele "$T" "$tmp/novrele" VIOLATED 'vnode use count'
check nonio "$T" "$tmp/nonio" VIOLATED 'u_nio is 0'
check noexit "$T" "$tmp/noexit" VIOLATED 'vn_lock with nothing locked'
check novtext "$T" "$tmp/novtext" VIOLATED 'VTEXT cleared with the last mapping'
exit $rc
