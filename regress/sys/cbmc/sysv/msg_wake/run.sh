#!/bin/sh
# Run sysv/msg_wake, msg_wake_rcv and msg_wake_rmid on the tree, on the
# tree with ../msg_nowait/nowait.diff (IPC_NOWAIT allocations may fail)
# and on the mutants, and check that each fails exactly the assertions
# listed below.  Exit status 0 if all do.
# usage: [ONLY=ere] sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/nowait"
cp "$top/sys/kern/sysv_msg.c" "$tmp/nowait/"
(cd "$tmp/nowait" && patch -s sysv_msg.c < "$T/../msg_nowait/nowait.diff") ||
    exit 2

OVER='num_msgs within msgtql'
LOST='writer asleep on the global limit only while at the limit'
COUNT='num_msgs counts live messages'
EIDRM='msgsnd: EIDRM if the queue was removed'
rc=0 ran=0

# check <name> <target> <override dir or ""> <expected RESULT> [assertion...]
check()
{
	name=$1 t=$2 od=$3 want=$4
	shift 4
	echo "$name $t" | grep -Eq "${ONLY:-.}" || return 0
	ran=1
	out=$tmp/$name.$(basename "$t").out
	nc=$([ "$want" = VERIFIED ] || echo 1)
	if [ -n "$od" ]; then
		CBMC_NO_COVER=$nc CBMC_OVERRIDE_DIR=$od \
		    sh "$C/cbmc.sh" "$C/$t" > "$out" 2>&1
	else
		CBMC_NO_COVER=$nc sh "$C/cbmc.sh" "$C/$t" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	fails=$(sed -n 's/^ *[0-9]* line [0-9]* \(.*\): FAILURE$/\1/p' "$out" |
	    sort -u)
	exp=$(for a in "$@"; do echo "$a"; done | sort -u)
	if [ "$got" = "$want" ] && [ "$fails" = "$exp" ]; then
		echo "ok   $name $t: $got${fails:+ ($(echo $fails))}"
	else
		echo "FAIL $name $t: $got, failed:"
		echo "$fails" | sed 's/^/	/'
		rc=1
	fi
	grep '^PHASE' "$out" | sed 's/^/	/'
}

for x in msg_wake msg_wake_rcv msg_wake_rmid; do
	check tree sysv/$x "" VERIFIED
	check nowait sysv/$x "$tmp/nowait" VERIFIED
done
check latebump sysv/msg_wake "$T/mutant_latebump" VIOLATED "$OVER"
check createout sysv/msg_wake "$T/mutant_createout" VIOLATED "$LOST"
check copyinout sysv/msg_wake "$T/mutant_copyinout" VIOLATED "$LOST"
check nodec sysv/msg_wake "$T/mutant_nodec" VIOLATED "$COUNT"
check sent sysv/msg_wake "$T/mutant_sent" VIOLATED "$EIDRM"
check rcvnowake sysv/msg_wake_rcv "$C/sysv/msg_wake_rcv/mutant_rcvnowake" \
    VIOLATED "$LOST"
check freenowake sysv/msg_wake_rmid \
    "$C/sysv/msg_wake_rmid/mutant_freenowake" VIOLATED "$LOST"
[ $ran = 1 ] || { echo "ONLY=$ONLY matches nothing"; exit 2; }
exit $rc
