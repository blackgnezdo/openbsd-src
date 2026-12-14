#!/bin/sh
# race.c runs (the reserve rule of fix4.diff).  About a minute.
# Each line: the options, the properties expected to fail, the result.
cd "$(dirname "$0")"
[ -f mut/nograce/copies_flag.c ] || sh mk-copies.sh
N=${NSTEPS:-12}
m() {	# expected failures, args
	e=$1; shift
	printf '%-46s expect %-22s got ' "$*" "$e"
	cbmc race.c -DNSTEPS=$N --unwind $((N + 2)) "$@" 2>&1 |
	    grep -E 'FAILURE|^VERIFICATION' | grep -oE '"[A-Z_]+:|^VERIFICATION [A-Z]+' |
	    tr -d '"' | tr '\n' ' '; echo
}
m "none"              -DPROMPT
m "PROG"              # a fault slower than the grace loses the reserve
m "PROG RSV RSV_INFAULT" -DTREE -DPROMPT
m "PROG"              -DPROMPT -DKALLOC	# kernel reserve users (not changed)
m "PROG RSV_INFAULT"  -DPROMPT -DFLAGCOPY='"mut/nograce/copies_flag.c"'
