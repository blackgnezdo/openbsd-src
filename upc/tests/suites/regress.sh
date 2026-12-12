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
	grep -E '^(FAIL|SKIP|DISABLED|XFAIL|XPASS)' /tmp/regress.log 2>/dev/null | sed 's/^/  /'
	rm -f /tmp/regress.log
	if [ $r = 0 ]; then say "PASS regress $d"; else fail "regress $d exit $r"; tail -40 /tmp/r.out; fi
done
vmstat -s > /tmp/vmstat.after
diff /tmp/vmstat.before /tmp/vmstat.after | grep -iE "file|dirty|writeback" | sed 's/^/  vmstat /'
umnt
finish
