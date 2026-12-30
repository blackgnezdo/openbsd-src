#!/bin/sh
# Run ext2fs/rename and check the results.  Exit status 0 if all are as
# expected.
#   tree	the tree, all lookup failures allowed
#   tree_remove	only fvp == tvp (nfsrv_rename), the source name gone
#   tree_src	only fvp != tvp, the source name gone
#   tree_tgt	only fvp != tvp, the target lookup failing
#   tree_nofail	the tree when no relookup fails
#   fix		with fix.diff, all lookup failures allowed
# and mutants of the fix, each without one piece of it:
#   m_remove	the vrele(fdvp) before VOP_REMOVE
#   m_remerr	the return when the relookup before VOP_REMOVE fails
#   m_vref	the vref(tdvp) before ext2fs_checkpath
#   m_check	the vrele(tdvp) when ext2fs_checkpath fails
#   m_tgt	the vrele(tdvp) after the target's relookup
#   m_src	the vrele(fdvp) after the source's relookup
#   m_out	the vrele(fdvp) at "out"
# usage: [J=n] sh run.sh	(from anywhere inside the tree; n runs at a
#	time, default 3)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
f=ext2fs_vnops.c
mkdir "$tmp/fix"
cp "$top/sys/ufs/ext2fs/$f" "$tmp/fix/"
(cd "$tmp/fix" && patch -s -p4 $f < "$T/fix.diff") || exit 2

# mutant <name> <perl substitution, on the whole fixed file>
mutant()
{
	mkdir "$tmp/$1"
	perl -0pe "$2" "$tmp/fix/$f" > "$tmp/$1/$f"
	cmp -s "$tmp/fix/$f" "$tmp/$1/$f" &&
	    { echo "mutant $1 is the fixed file"; exit 2; }
}
mutant m_remove 's/\t\tvrele\(fdvp\);\n(\t\treturn \(VOP_REMOVE)/$1/'
mutant m_remerr 's/if \(\(error = (vfs_relookup\(fdvp, &fvp, fcnp\))\) != 0\)\n\t\t\treturn \(error\);[^\n]*/(void)$1;/'
mutant m_vref 's/\t\tvref\(tdvp\);\n//'
mutant m_check 's/\t\t\tvrele\(tdvp\);\n(\t\t\tgoto out;)/$1/'
mutant m_tgt 's/\t\tvrele\(tdvp\);\t[^\n]*\n//'
mutant m_src 's/(\tif \(vfs_relookup\(fdvp, &fvp, fcnp\) == 0)\)\n/$1 && 0)\n/'
mutant m_out 's/(\nout:\n)\tvrele\(fdvp\);\n/$1/'

# target <name> <SRC_ERR> <TGT_ERR> <HARDLINK>
target()
{
	mkdir "$tmp/t_$1"
	for x in "$T"/*; do [ -f "$x" ] && cp "$x" "$tmp/t_$1/"; done
	{ echo "#define SRC_ERR $2"; echo "#define TGT_ERR $3"
	    echo "#define HARDLINK $4"; cat "$T/harness.c"; } \
	    > "$tmp/t_$1/harness.c"
}
target remove 1 0 1
target src 1 0 0
target tgt 0 1 0
target nofail 0 0 2
n=0

# check <name> <target> <override dir or ""> <expected RESULT>
#     <assertion that must fail or "">
# in the background, J at a time; the output is printed at the end
check()
{
	n=$((n + 1))
	check1 "$@" > "$tmp/$(printf %02d $n).res" &
	[ $((n % ${J:-3})) -eq 0 ] && wait
}
check1()
{
	out=$tmp/$1.out
	nc=$([ "$4" = VERIFIED ] || echo 1)
	if [ -n "$3" ]; then
		CBMC_NO_COVER=$nc CBMC_OVERRIDE_DIR=$3 \
		    sh "$C/cbmc.sh" "$2" > "$out" 2>&1
	else
		CBMC_NO_COVER=$nc sh "$C/cbmc.sh" "$2" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	if [ "$got" = "$4" ] &&
	    { [ -z "$5" ] || grep -q "$5: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${5:+ ($5)}"
	else
		echo "FAIL $1: $got"
	fi
	grep FAILURE "$out" | sed 's/^/	/'
}

under='vrele of a vnode with references'
bal='references balanced'
check tree "$T" "" VIOLATED "$under"
check tree_remove "$tmp/t_remove" "" VIOLATED 'VOP_REMOVE of a vnode'
check tree_src "$tmp/t_src" "" VIOLATED "$under"
check tree_tgt "$tmp/t_tgt" "" VIOLATED "$under"
check tree_nofail "$tmp/t_nofail" "" VERIFIED
check fix "$T" "$tmp/fix" VERIFIED
check m_remove "$T" "$tmp/m_remove" VIOLATED "$bal"
check m_remerr "$T" "$tmp/m_remerr" VIOLATED 'VOP_REMOVE of a vnode'
check m_vref "$T" "$tmp/m_vref" VIOLATED "$under"
check m_check "$T" "$tmp/m_check" VIOLATED "$bal"
check m_tgt "$T" "$tmp/m_tgt" VIOLATED "$bal"
check m_src "$T" "$tmp/m_src" VIOLATED "$bal"
check m_out "$T" "$tmp/m_out" VIOLATED "$bal"
wait
cat "$tmp"/*.res
[ $(cat "$tmp"/*.res | grep -c "^ok ") -eq $n ]
