# 1.188: a failed NFS mount (root GETATTR fails after nfs_nget) must drain the
# mount before it is freed.  progs/s2_188 makes 300 mount(2) attempts against
# a fake NFSv2 server that denies every call; each fails in mountnfs().  Stock
# frees the nfsmount while the root nfsnode/vnode, the vnode list of the
# mount and the nm_rtimeout timer still use it.  The suite then reads many
# files so that vnodes are recycled (nfs_reclaim of the orphan root vnode
# looks at the freed nfsmount) and waits for timers.  Panic or pool
# corruption on S0 is the BUG outcome (no S1CHK line, upcrun reports the
# fault); a clean run is OK.  Probabilistic on S0.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.188"
info
buildprogs

c188() {
	mkdir -p $N1
	_mv=$(sysctl -n kern.maxvnodes)
	_n=$((_mv * 2))
	[ $_n -gt 60000 ] && _n=60000
	echo "INFO kern.maxvnodes $_mv, reading $_n files after the mounts"
	s2_188 $N1 300 > /tmp/c188.out 2>&1
	cat /tmp/c188.out
	grep -aq '^S1CHK 1.188 ' /tmp/c188.out && return
	say "mounts done, recycling vnodes"
	timed 240 sh -c "find /usr /bin /sbin /etc /var -xdev -type f 2>/dev/null | head -$_n | xargs cat > /dev/null 2>&1"
	[ $? = 124 ] && echo "INFO vnode recycling still running after 240 s"
	sleep 5
	sync
	if mount | grep -q " on $N1 "; then
		v 1.188 SKIP "a fake mount is still present"
	else
		v 1.188 OK "300 failed mounts, $_n files read and 5 s of timers: no fault (S0 may need more tries)"
	fi
}
chk 1.188 c188
sync
finish
