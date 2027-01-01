# exit1 and wait4(2) with a tracer that isn't the parent: progs/tracerexit.c.
#   TE_MODES	"mode:rounds ..." (lost:3 status:10 panic:3 orphan:50 race:2000)
# Prints one line per mode: R2CHK <mode> OK|BUG|SKIP.  A mode that panics has
# none; the last RUN line then names it.
. /root/upc/lib.sh
: ${TE_MODES:="lost:3 status:10 panic:3 orphan:50 race:2000"}
say "BEGIN tracerexit $TE_MODES"
info
ulimit -p $(ulimit -Hp)
# not in $B: it runs as nobody, who can't get into /root
P=/usr/local/bin/tracerexit
cc -O2 -Wall -o $P $T/progs/tracerexit.c && chmod 755 $P ||
	{ fail "cc tracerexit"; finish; exit 1; }
for x in $TE_MODES; do
	m=${x%:*}
	run $m $P $m ${x#*:}
	case $? in
	0)	say "R2CHK $m OK" ;;
	1)	say "R2CHK $m BUG" ;;
	*)	say "R2CHK $m SKIP the test itself failed" ;;
	esac
done
finish
