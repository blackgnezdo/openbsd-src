#!/bin/sh
# models_changed.sh OLD [NEW]
# Which kernel functions that a proof target models, or checks with their
# real body, changed between two commits (NEW defaults to HEAD)?
#
# A harness model of a function whose behaviour upstream changed keeps
# passing; nothing else reports it.  A change to a function a target
# checks is worth reading for another reason: if it fixes a defect that
# the target's properties exclude, the target passed on the defective
# code and its harness has a hole.
#
# A target models a function when its replace file redirects it, or when
# harness.c defines a function of the same name as one a kernel .c file
# defines (the file is then left out of the target).  For every such
# function defined in a sys/ .c file that differs between OLD and NEW,
# the body at OLD and at NEW is compared.  Output, one line each:
#	CHANGED name file: target ...
#	GONE    name file: target ...	(defined at OLD, not at NEW)
# A target checks a function with its real body when the function's file
# is in the target's sources and its name in keep, or when the file is in
# included and the name is in neither nobody nor replace.  For these:
#	KEPT    name file: target ...	(body differs)
# Exit status: 0 if no CHANGED/GONE lines, 1 if any CHANGED/GONE line was
# printed, 2 on usage or git error (e.g. shallow clone missing OLD).
#
# Relies on KNF: a definition has the function's name at the start of a
# line and its closing brace alone at the start of a line.  A line that
# ends in a semicolon is taken for a prototype or a macro use.  Not seen:
# macros and header inline functions that a model stands in for, and a
# function moved to another file (it shows as GONE).
#
# Run from anywhere inside the tree.
set -eu
old=${1:?usage: models_changed.sh OLD [NEW]}
new=${2:-HEAD}
top=$(git rev-parse --show-toplevel) || exit 2
cd "$top" || exit 2

for rev in "$old" "$new"; do
	if ! git rev-parse --verify "${rev}^{commit}" >/dev/null 2>&1; then
		echo "models_changed.sh: commit '$rev' not present locally (shallow clone? fetch deeper history first)" >&2
		exit 2
	fi
done

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

find regress/sys/cbmc -name harness.c -not -path '*/selftest/*' | sort > "$tmp/harnesses"

# name<TAB>target for everything the targets model
while IFS= read -r h; do
	t=${h#regress/sys/cbmc/}; t=${t%/harness.c}
	d=${h%/harness.c}
	if [ -f "$d/replace" ]; then
		sed -n 's/^\([A-Za-z_][A-Za-z0-9_]*\):.*/\1/p' "$d/replace" |
		    sed "s|\$|	$t|"
	fi
	{ grep -v ';[[:space:]]*$' "$h" || true; } |
	    sed -n 's/^\([A-Za-z_][A-Za-z0-9_]*\)(.*/\1/p' |
	    { grep -vx main || true; } |
	    sed "s|\$|	$t|"
done < "$tmp/harnesses" | sort -u > "$tmp/modelled"
cut -f1 "$tmp/modelled" | sort -u > "$tmp/names"

# body FILE-CONTENT NAME: the definition, from its name to its brace
body() {
	awk -v f="$2" 'index($0, f "(") == 1 && $0 !~ /;[ \t]*$/ { p = 1 }
	    p { print } p && $0 == "}" { exit }' "$1"
}

rc=0
git diff --name-only "$old" "$new" -- sys | { grep '\.c$' || true; } > "$tmp/files"
while IFS= read -r file; do
	[ -n "$file" ] || continue
	git show "$old:$file" > "$tmp/a" 2>/dev/null || : > "$tmp/a"
	git show "$new:$file" > "$tmp/b" 2>/dev/null || : > "$tmp/b"
	{ grep -v ';[[:space:]]*$' "$tmp/a" || true; } |
	    sed -n 's/^\([A-Za-z_][A-Za-z0-9_]*\)(.*/\1/p' | sort -u |
	    comm -12 - "$tmp/names" > "$tmp/cand"
	while IFS= read -r fn; do
		[ -n "$fn" ] || continue
		body "$tmp/a" "$fn" > "$tmp/fa"
		body "$tmp/b" "$fn" > "$tmp/fb"
		cmp -s "$tmp/fa" "$tmp/fb" && continue
		[ -s "$tmp/fb" ] && w=CHANGED || w=GONE
		ts=$(awk -F'\t' -v f="$fn" '$1 == f { printf " %s", $2 }' \
		    "$tmp/modelled")
		echo "$w $fn $file:$ts"
		rc=1
	done < "$tmp/cand"

	# functions of this file that targets check with their real body
	rel=${file#sys/}
	: > "$tmp/kept_raw"
	while IFS= read -r h; do
		d=${h%/harness.c}
		t=${d#regress/sys/cbmc/}
		for k in sources included; do
			[ -f "$d/$k" ] && grep -qxF "$rel" "$d/$k" || continue
			if [ "$k" = sources ]; then
				sed 's/#.*//' "$d/keep" 2>/dev/null |
				    tr -s ' \t' '\n\n'
			else
				{ sed 's/#.*//' "$d/nobody" 2>/dev/null |
				    tr -s ' \t' '\n\n'
				  sed -n 's/^\([A-Za-z_][A-Za-z0-9_]*\):.*/\1/p' \
				    "$d/replace" 2>/dev/null; } |
				    sort -u > "$tmp/drop"
				{ grep -v ';[[:space:]]*$' "$tmp/a" || true; } |
				    sed -n 's/^\([A-Za-z_][A-Za-z0-9_]*\)(.*/\1/p' |
				    sort -u | comm -23 - "$tmp/drop"
			fi | { grep . || true; } | sed "s|\$|	$t|" >> "$tmp/kept_raw"
		done
	done < "$tmp/harnesses"
	sort -u "$tmp/kept_raw" > "$tmp/kept"
	cut -f1 "$tmp/kept" | sort -u | while IFS= read -r fn; do
		[ -n "$fn" ] || continue
		body "$tmp/a" "$fn" > "$tmp/fa"
		[ -s "$tmp/fa" ] || continue
		body "$tmp/b" "$fn" > "$tmp/fb"
		cmp -s "$tmp/fa" "$tmp/fb" && continue
		ts=$(awk -F'\t' -v f="$fn" '$1 == f { printf " %s", $2 }' \
		    "$tmp/kept")
		echo "KEPT $fn $file:$ts"
	done
done < "$tmp/files"
exit $rc
