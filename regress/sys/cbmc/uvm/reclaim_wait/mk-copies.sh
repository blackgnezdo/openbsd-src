#!/bin/sh
# Regenerate the verbatim copies from this checkout's sys/uvm (UPC without
# the fix) and from it with fix3.diff applied (= upc-fault-wait.diff), and
# the mutants' copies under mut/.  Then `git diff .` shows any drift
# between the committed copies and the source.
set -e
cd "$(dirname "$0")"
here=$(pwd) top=$(git rev-parse --show-toplevel) t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
mkdir -p "$t/tree/sys" "$t/fix/sys"
cp -R "$top/sys/uvm" "$t/tree/sys/"
cp -R "$top/sys/uvm" "$t/fix/sys/"
(cd "$t/fix" && patch -s -p1 < "$here/fix3.diff")
./extract.sh "$t/tree/sys/uvm" copies_tree.c "UPC sys/uvm"
./extract.sh "$t/fix/sys/uvm" copies_fix.c "UPC sys/uvm + fix3.diff"
for m in mutant-*.diff; do
	n=${m#mutant-}; n=${n%.diff}
	rm -rf "$t/m"; mkdir -p "$t/m/sys" mut/$n
	cp -R "$t/fix/sys/uvm" "$t/m/sys/"
	(cd "$t/m" && patch -s -p1 < "$here/$m")
	./extract.sh "$t/m/sys/uvm" mut/$n/copies_fix.c "fix3 + $m"
	rm -f mut/$n/copies_flag.c
done
