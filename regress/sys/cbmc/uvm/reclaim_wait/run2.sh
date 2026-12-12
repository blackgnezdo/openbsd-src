#!/bin/sh
# O3 second fix (fix2.diff): who is killed.  About 5 minutes.
cd "$(dirname "$0")"
m() { echo "== $*"; cbmc model2.c "$@" --object-bits 14 | grep -E 'FAILURE|^VERIFICATION'; }
m -DTREE -DNROUNDS=45 --unwind 47	# tree: VICTIM and LIVE_H fail
m -DNROUNDS=41 --unwind 43		# fix2: all hold (LIVE_H fails at 40)
m -DSONLY -DNROUNDS=161 --unwind 163	# fix2: LIVE_S holds (fails at 160)
