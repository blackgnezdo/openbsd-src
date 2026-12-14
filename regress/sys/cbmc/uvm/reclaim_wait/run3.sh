#!/bin/sh
# model3.c runs.  ./run3.sh            the inductive proof and mutants (1 min)
#                 ./run3.sh bounded    the bounded runs as well (~1 h)
# Each line: the options, the properties expected to fail, the result.
cd "$(dirname "$0")"
m() {	# expected failures, args
	e=$1; shift
	printf '%-44s expect %-22s got ' "$*" "$e"
	s=$(date +%s)
	cbmc model3.c "$@" --object-bits 14 2>&1 |
	    grep -E 'FAILURE|^VERIFICATION' | grep -oE '"[A-Z_]+:|^VERIFICATION [A-Z]+' |
	    tr -d '"' | tr '\n' ' '
	echo "($(( $(date +%s) - s ))s)"
}
[ -f mut/amap/copies_fix.c ] || sh mk-copies.sh
m "none"                -DINDUCT
m "none"                -DINDUCT -DLOWFREE
m "EXPIRE EARLY STEP"   -DINDUCT -DTREE
m "EXPIRE STEP"         -DINDUCT -DALLOW_EBUSY
for n in amap pmap anon; do
	m "EXPIRE STEP"  -DINDUCT -DCOPIES="\"mut/$n/copies_fix.c\""
done
m "BALANCE"             -DINDUCT -DCOPIES='"mut/balance/copies_fix.c"'
m "EARLY"               -DINDUCT -DCOPIES='"mut/small/copies_fix.c"'
m "LIVE_H"              -DNROUNDS=8 --unwind 10		# VICTIM holds
m "VICTIM LIVE_H"       -DNROUNDS=8 --unwind 10 -DCOPIES='"mut/small/copies_fix.c"'
[ "$1" = bounded ] || exit 0
m "none"                -DNROUNDS=41 --unwind 43
m "LIVE_H"              -DNROUNDS=40 --unwind 42
m "LIVE_H STEP"         -DTREE -DNROUNDS=45 --unwind 47
