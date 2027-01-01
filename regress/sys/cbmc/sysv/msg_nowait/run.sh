#!/bin/sh
# Run sysv/msg_nowait on the tree, on the tree with nowait.diff and on
# mutants of the patched file, and check that each fails exactly the
# assertions listed below.  Exit status 0 if all do.  The mutants of the
# wakeups after a failed allocation run on sysv/msg_wake.
# usage: [ONLY=ere] sh run.sh		(from anywhere inside the tree)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
f=sysv_msg.c
mkdir "$tmp/nowait"
cp "$top/sys/kern/$f" "$tmp/nowait/"
(cd "$tmp/nowait" && patch -s $f < "$T/nowait.diff") || exit 2

# mutant <name> <perl substitution on the whole patched file>
mutant()
{
	mkdir "$tmp/$1"
	perl -0pe "$2" "$tmp/nowait/$f" > "$tmp/$1/$f"
	cmp -s "$tmp/nowait/$f" "$tmp/$1/$f" &&
	    { echo "mutant $1 is the unchanged file"; exit 2; }
}
mutant nofree 's/\t\t\tmsg_free\(msg\);\n(\t\t\treturn \(EAGAIN\);)/$1/'
mutant nodec 's/(pool_put\(&sysvmsgpl, msg\);\n\t\t)num_msgs--;/$1if (msg != NULL)\n\t\t\tnum_msgs--;/'
mutant eidrm_create 's/else\n\t\t\terror = EAGAIN;/else\n\t\t\terror = EIDRM;/'
mutant eidrm_copyin 's/return \(EAGAIN\);/return (EIDRM);/'
mutant eagain_dying 's/error = EIDRM;\n\t\telse\n/error = EAGAIN;\n\t\telse\n/'
mutant wait_copyin 's/(waitflag = )\(msgflg & IPC_NOWAIT\) \? M_DONTWAIT : M_WAIT;/$1M_WAIT;/'
mutant dontwait_copyin 's/(waitflag = )\(msgflg & IPC_NOWAIT\) \? M_DONTWAIT : M_WAIT;/$1M_DONTWAIT;/'
mutant wait_create 's/\(\(msgflg & IPC_NOWAIT\) \? PR_NOWAIT : PR_WAITOK\)/PR_WAITOK/'
mutant dontwait_create 's/\(\(msgflg & IPC_NOWAIT\) \? PR_NOWAIT : PR_WAITOK\)/PR_NOWAIT/'
mutant nonull 's/\t\tif \(m == NULL\) \{\n\t\t\tmsg_free\(msg\);\n\t\t\treturn \(EAGAIN\);\n\t\t\}\n//'
mutant bigm 's/ulmin\(xfer, MLEN\)/ulmin(xfer, MCLBYTES)/'
mutant nowake_create 's/(if \(\(msg = msg_create\(que, msgflg\)\) == NULL\) \{\n)\t\tque_wakewriters\(\);\n/$1/'
mutant nowake_copyin 's/(if \(error\) \{\n)\t\tque_wakewriters\(\);\n/$1/'

rc=0 ran=0
# check <name> <target> <override dir or ""> <expected RESULT> [assertion...]
check()
{
	name=$1 t=$2 od=$3 want=$4
	shift 4
	echo "$name $t" | grep -Eq "${ONLY:-.}" || return 0
	ran=1
	out=$tmp/$name.out
	nc=$([ "$want" = VERIFIED ] || [ "$name" = tree ] || echo 1)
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
		echo "ok   $name $t: $got"
	else
		echo "FAIL $name $t: $got, failed:"
		rc=1
	fi
	[ -z "$fails" ] || echo "$fails" | sed 's/^/	/'
	grep '^PHASE' "$out" | sed 's/^/	/'
}

n=sysv/msg_nowait
check tree $n "" VIOLATED 'IPC_NOWAIT: pool_get does not sleep' \
    'IPC_NOWAIT: m_get does not sleep' 'IPC_NOWAIT: m_clget does not sleep'
check nowait $n "$tmp/nowait" VERIFIED
# mut <name> assertion...
mut()
{
	m=$1
	shift
	check $m $n "$tmp/$m" VIOLATED "$@"
}
ZNUM='error: num_msgs as before'
ZMBUF='error: no mbuf left'
NEVER='without IPC_NOWAIT: never EAGAIN'
ONLY_EAGAIN='EAGAIN only for no space or a failed allocation'
EIDRM='EIDRM only for a removed queue'
mut nofree "$ZNUM" "$ZMBUF" 'error: no message left'
mut nodec "$ZNUM"
mut eidrm_create "$EIDRM"
mut eidrm_copyin "$EIDRM"
mut eagain_dying "$ONLY_EAGAIN" "$NEVER" 'queue removed in msg_create: EIDRM'
mut wait_copyin 'IPC_NOWAIT: m_get does not sleep' \
    'IPC_NOWAIT: m_clget does not sleep'
mut dontwait_copyin "$ONLY_EAGAIN" "$NEVER" \
    'without IPC_NOWAIT: m_get may sleep' \
    'without IPC_NOWAIT: m_clget may sleep'
mut wait_create 'IPC_NOWAIT: pool_get does not sleep'
mut dontwait_create "$ONLY_EAGAIN" "$NEVER" \
    'without IPC_NOWAIT: pool_get may sleep'
mut nonull 'a failed allocation is an error' "$ZMBUF" \
    'dereference failure: pointer NULL in *mm' \
    'dereference failure: pointer NULL in m->m_hdr' \
    'dereference failure: pointer outside object bounds in *mm' \
    'dereference failure: pointer outside object bounds in m->m_hdr' \
    'success: mbuf lengths and copyins sum to msgsz'
mut bigm 'copyin: kernel buffer writable for len' \
    'success: m_len fits the storage'
for m in nowake_create nowake_copyin; do
	check $m sysv/msg_wake "$tmp/$m" VIOLATED \
	    'writer asleep on the global limit only while at the limit'
done
[ $ran = 1 ] || { echo "ONLY=$ONLY matches nothing"; exit 2; }
exit $rc
