#!/bin/sh
# Run sysv/msg_wake, msg_wake_rcv and msg_wake_rmid on the tree, on the
# tree with patch.diff (the patch as posted), with fix.diff (the same
# patch with sys_msgsnd() returning error, not 0, after msg_enqueue)
# and on the mutants of fix.diff, and check that each fails exactly
# the assertions listed below.  Exit status 0 if all do.
# usage: sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
for d in sent fix; do
	mkdir "$tmp/$d"
	cp "$top/sys/kern/sysv_msg.c" "$tmp/$d/"
done
(cd "$tmp/sent" && patch -s sysv_msg.c < "$T/patch.diff") || exit 2
(cd "$tmp/fix" && patch -s sysv_msg.c < "$T/fix.diff") || exit 2

OVER='num_msgs within msgtql'
LOST='writer asleep on the global limit only while at the limit'
COUNT='num_msgs counts live messages'
EIDRM='msgsnd: EIDRM if the queue was removed'
rc=0

# check <name> <target> <override dir or ""> <expected RESULT> [assertion...]
check()
{
	name=$1 t=$2 od=$3 want=$4
	shift 4
	out=$tmp/$name.$(basename "$t").out
	if [ -n "$od" ]; then
		CBMC_NO_COVER=$([ "$want" = VERIFIED ] || echo 1) \
		    CBMC_OVERRIDE_DIR=$od sh "$C/cbmc.sh" "$C/$t" > "$out" 2>&1
	else
		CBMC_NO_COVER=1 sh "$C/cbmc.sh" "$C/$t" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	fails=$(sed -n 's/^ *[0-9]* line [0-9]* \(.*\): FAILURE$/\1/p' "$out" |
	    sort -u)
	exp=$(for a in "$@"; do echo "$a"; done | sort -u)
	if [ "$got" = "$want" ] && [ "$fails" = "$exp" ]; then
		echo "ok   $name $t: $got"
	else
		echo "FAIL $name $t: $got, failed:"
		echo "$fails" | sed 's/^/	/'
		rc=1
	fi
}

check tree sysv/msg_wake "" VIOLATED "$OVER" "$LOST"
check tree sysv/msg_wake_rcv "" VIOLATED "$LOST"
check tree sysv/msg_wake_rmid "" VIOLATED "$LOST"
check sent sysv/msg_wake "$tmp/sent" VIOLATED "$EIDRM"
check sent sysv/msg_wake_rcv "$tmp/sent" "UNQUALIFIED (no failures, reachability unknown)"
check sent sysv/msg_wake_rmid "$tmp/sent" "UNQUALIFIED (no failures, reachability unknown)"
check fix sysv/msg_wake "$tmp/fix" VERIFIED
check fix sysv/msg_wake_rcv "$tmp/fix" VERIFIED
check fix sysv/msg_wake_rmid "$tmp/fix" VERIFIED
check latebump sysv/msg_wake "$T/mutant_latebump" VIOLATED "$OVER"
check createout sysv/msg_wake "$T/mutant_createout" VIOLATED "$LOST"
check copyinout sysv/msg_wake "$T/mutant_copyinout" VIOLATED "$LOST"
check nodec sysv/msg_wake "$T/mutant_nodec" VIOLATED "$COUNT"
check sent sysv/msg_wake "$T/mutant_sent" VIOLATED "$EIDRM"
check rcvnowake sysv/msg_wake_rcv "$C/sysv/msg_wake_rcv/mutant_rcvnowake" \
    VIOLATED "$LOST"
check freenowake sysv/msg_wake_rmid \
    "$C/sysv/msg_wake_rmid/mutant_freenowake" VIOLATED "$LOST"
exit $rc
