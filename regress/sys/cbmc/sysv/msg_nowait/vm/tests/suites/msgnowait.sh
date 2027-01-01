# msgsnd(2) with IPC_NOWAIT: progs/msgnowait.c.
#   MN_MODES	"basic starve race:secs ..." (basic starve race:300 basic)
# Prints one line per mode: M1CHK <mode> OK|BUG|SKIP.
. /root/upc/lib.sh
: ${MN_MODES:="basic starve race:300 basic"}
say "BEGIN msgnowait $MN_MODES"
info
ulimit -p $(ulimit -Hp)
ulimit -n $(ulimit -Hn)
mkdir -p $B
cc -O2 -Wall -o $B/msgnowait $T/progs/msgnowait.c ||
	{ fail "cc msgnowait"; finish; exit 1; }
vmstat -m | grep -E '^(Name|mbufpl|mcl2k |sysvmsg)' | sed 's/^/  before /'
for x in $MN_MODES; do
	m=${x%:*} a=
	[ $m = $x ] || a=${x#*:}
	run $m $B/msgnowait $m $a
	case $? in
	0)	say "M1CHK $m OK" ;;
	1)	say "M1CHK $m BUG" ;;
	*)	say "M1CHK $m SKIP the test itself failed" ;;
	esac
done
vmstat -m | grep -E '^(Name|mbufpl|mcl2k |sysvmsg)' | sed 's/^/  after /'
finish
