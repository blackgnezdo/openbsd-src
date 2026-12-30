#!/bin/sh
# Run msdosfs/rename and check the results.  Exit status 0 if all are
# as expected.
#   tree	the tree
#   patch	with patch.diff (msdosfs_rename clears DE_RENAME at "out"
#		only when it set it)
#   both	with patch.diff and fix.diff (the directory references held
#		as ufs_rename holds them)
# with these lookup failures allowed:
#   (none)	the source name disappears (ENOENT)
#   _noent	none (SRC_ENOENT 0)
#   _eio	the target's lookup fails (RELOOKUP_EIO 1, SRC_ENOENT 0)
#   _all	both
# Mutants of patch.diff: noclear (no clear), inverted (its condition).
# Mutants of both, each undoing the part of fix.diff that comes from one
# revision of ufs_vnops.c, with both failures allowed:
#   r158early	the vrele(fdvp) before the relookups is back
#   r158out	no vrele(fdvp) at "out"
#   r161	no vref(tdvp) before doscheckpath
#   r167	vrele(fdvp) after the source's relookup even if it failed
#   r167none	no vrele(fdvp) after the source's relookup
#   r175	no vrele(tdvp) when doscheckpath fails
#   r176	no vrele(tdvp) after the target's relookup
# usage: [J=n] sh run.sh	(from anywhere inside the tree; n runs at a
#	time, default 3)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
f=msdosfs_vnops.c
mkdir "$tmp/fix" "$tmp/both"
cp "$top/sys/msdosfs/$f" "$tmp/fix/"
(cd "$tmp/fix" && patch -s -p3 $f < "$T/patch.diff") || exit 2
cp "$tmp/fix/$f" "$tmp/both/"
(cd "$tmp/both" && patch -s $f < "$T/fix.diff") || exit 2

# mutant <name> <fix or both> <perl substitution, on the whole file>
mutant()
{
	mkdir "$tmp/$1"
	perl -0pe "$3" "$tmp/$2/$f" > "$tmp/$1/$f"
	cmp -s "$tmp/$2/$f" "$tmp/$1/$f" &&
	    { echo "mutant $1 is the unchanged file"; exit 2; }
}
mutant noclear fix 's/(\n\tif \(doingdirectory\)\n)\t\tip->de_flag &= ~DE_RENAME;/$1\t\t;/'
mutant inverted fix 's/\n\tif \(doingdirectory\)(\n\t\tip->de_flag &= ~DE_RENAME;)/\n\tif (!doingdirectory)$1/'
mutant r158early both 's/(\t\tnewparent = 1;\n)/$1\tvrele(fdvp);\n/'
mutant r158out both 's/(\nout:\n)\tvrele\(fdvp\);\n/$1/'
mutant r161 both 's/\t\tvref\(tdvp\);\n//'
mutant r167 both 's/\tif \((vfs_relookup\(fdvp, &fvp, fcnp\)) == 0\)\n\t/\t(void)$1;\n/'
mutant r167none both 's/(\tif \(vfs_relookup\(fdvp, &fvp, fcnp\) == 0)\)\n/$1 && 0)\n/'
mutant r175 both 's/\t\t\tvrele\(tdvp\);\n(\t\t\tgoto out;)/$1/'
mutant r176 both 's/\t\tvrele\(tdvp\); [^\n]*\n//'

# target <name> <SRC_ENOENT> <RELOOKUP_EIO>
target()
{
	mkdir "$tmp/t_$1"
	for x in "$T"/*; do [ -f "$x" ] && cp "$x" "$tmp/t_$1/"; done
	{ echo "#define SRC_ENOENT $2"; echo "#define RELOOKUP_EIO $3"
	    cat "$T/harness.c"; } > "$tmp/t_$1/harness.c"
}
target noent 0 0
target eio 0 1
target all 1 1
n=0

# check <name> <target> <override dir or ""> <expected RESULT>
#     <assertion that must fail or ""> <assertion that must not fail or "">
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
	    { [ -z "$5" ] || grep -q "$5: FAILURE" "$out"; } &&
	    { [ -z "$6" ] || ! grep -q "$6: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${5:+ ($5)}${6:+ (not: $6)}"
	else
		echo "FAIL $1: $got"
		grep FAILURE "$out" | sed 's/^/	/'
	fi
}

uaf='deallocated dynamic object in ip->de_flag'
under='vrele of a vnode with references'
bal='references balanced'
check tree "$T" "" VIOLATED "$uaf"
check tree_noent "$tmp/t_noent" "" VIOLATED "$uaf"
check patch "$T" "$tmp/fix" VIOLATED "$under" "$uaf"
check patch_noent "$tmp/t_noent" "$tmp/fix" VERIFIED
check patch_eio "$tmp/t_eio" "$tmp/fix" VIOLATED "$under"
check noclear "$tmp/t_noent" "$tmp/noclear" VIOLATED \
    'DE_RENAME cleared when the directory rename ends'
check inverted "$tmp/t_noent" "$tmp/inverted" VIOLATED "$uaf"
check both "$T" "$tmp/both" VERIFIED
check both_eio "$tmp/t_eio" "$tmp/both" VERIFIED
check both_all "$tmp/t_all" "$tmp/both" VERIFIED
check r158early "$tmp/t_all" "$tmp/r158early" VIOLATED "$under"
check r158out "$tmp/t_all" "$tmp/r158out" VIOLATED "$bal"
check r161 "$tmp/t_all" "$tmp/r161" VIOLATED "$under"
check r167 "$tmp/t_all" "$tmp/r167" VIOLATED "$under"
check r167none "$tmp/t_all" "$tmp/r167none" VIOLATED "$bal"
check r175 "$tmp/t_all" "$tmp/r175" VIOLATED "$bal"
check r176 "$tmp/t_all" "$tmp/r176" VIOLATED "$bal"
wait
cat "$tmp"/*.res
[ $(cat "$tmp"/*.res | grep -c "^ok ") -eq $n ]
