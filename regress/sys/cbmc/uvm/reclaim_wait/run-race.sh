#!/bin/sh
# race.c runs (fix3's reserve flag).  Under a minute.
# Each line: the options, the properties expected to fail, the result.
cd "$(dirname "$0")"
N=${NSTEPS:-12}
m() {	# expected failures, args
	e=$1; shift
	printf '%-34s expect %-18s got ' "$*" "$e"
	cbmc race.c -DNSTEPS=$N --unwind $((N + 2)) "$@" 2>&1 |
	    grep -E 'FAILURE|^VERIFICATION' | grep -oE '"[A-Z_]+:|^VERIFICATION [A-Z]+' |
	    tr -d '"' | tr '\n' ' '; echo
}
m "PROG"             # fix: RSV holds; PROG lost in the wakeup-to-retry window
m "PROG RSV"         -DTREE
m "PROG RSV_INFAULT" -DRSV_INFAULT   # names that window
m "PROG RSV"         -DRACY -DRACY_ONLY=2   # fault starts after the flag read
m "PROG"             -DRACY -DRACY_ONLY=1   # frees during the flag read: RSV holds
m "PROG"             -DKALLOC        # other reserve users
m "none"             -DHOLD -DRSV_INFAULT   # variant: counted until retry succeeds
m "PROG RSV"         -DHOLD -DRSV_INFAULT -DRACY   # variant keeps the start race
