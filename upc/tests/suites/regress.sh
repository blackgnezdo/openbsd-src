# The UPC tree's regress suites.  REGRESS_DIRS overrides the list.  The test
# disk sd1 holds an FFS at /mnt/t for upc_bench and vnode_recycle.
. /root/upc/lib.sh
: ${REGRESS_DIRS:="sys/uvm/upc sys/kern/msync_file sys/kern/vnode_recycle sys/kern/upc_bench sys/ffs/ffs sys/ffs/mfs"}
say "BEGIN regress $REGRESS_DIRS"
info
mkfs1; mnt
vmstat -s > /tmp/vmstat.before
for d in $REGRESS_DIRS; do
	say "REGRESS $d"
	(cd /usr/src/regress/$d && make REGRESS_TMPDIR=$M TMPDIR=$M VNODE_RECYCLE_DIR=$M \
	    REGRESS_LOG=/tmp/regress.log regress) > /tmp/r.out 2>&1
	r=$?
	sed 's/^/  /' /tmp/regress.log 2>/dev/null
	nf=$(grep -cE '^(FAIL|XPASS)' /tmp/regress.log 2>/dev/null)
	ns=$(grep -c '^SKIP' /tmp/regress.log 2>/dev/null)
	rm -f /tmp/regress.log
	if [ $r = 0 ] && [ "${nf:-0}" = 0 ]; then say "PASS regress $d (skipped ${ns:-0})"
	else fail "regress $d exit $r, $nf failed"; grep -B2 -A25 -E 'FAILED|Error' /tmp/r.out | tail -60; fi
done
vmstat -s > /tmp/vmstat.after
diff /tmp/vmstat.before /tmp/vmstat.after | grep -iE "file|dirty|writeback" | sed 's/^/  vmstat /'
umnt
finish
