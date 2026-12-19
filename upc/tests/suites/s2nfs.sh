# S2 NFS checks against the guest's own nfsd on loopback (no panic expected on
# either kernel): 1.147 (guard for the fixup), 1.148, 1.149, 1.86, 1.203.
# The server file system is a FFS on vnd0 over a file in /var/tmp/s1.
# 1.86 leaves a stock kernel with leaked vnode references on that file system;
# the suite never unmounts it.  1.147, 1.148, 1.149 and 1.86 send hand-made
# RPCs to nfsd (progs/s2_*.c); 1.203 needs a fake server (the client leaks only
# when it receives a MSG_DENIED reply, which a real nfsd never sends to a
# client it accepted).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2nfs"
info
buildprogs
s1_clean
nfs_server_fs 16 -b 8192 -f 1024 || { fail "server filesystem"; finish; exit 1; }
nfs_daemons
nfs_export $T1 || { fail "export of $T1"; finish; exit 1; }
echo "INFO nfsd: $(ps -ax | grep '[n]fsd' | head -3 | tr '\n' ';')"

# 1.147: the patch needs the fixup; stock and S1 are both expected OK
chk 1.147 s2_147 $T1 3000

# 1.148: empty TCP record between two requests and a third
chk 1.148 s2_148 10

# 1.149: non-final fragments left behind when the connection closes
c149() {
	sync; sleep 2
	_m0=$(mbufinuse)
	s2_149 3000
	sleep 3
	_m1=$(mbufinuse)
	_d=$((_m1 - _m0))
	echo "INFO mbufs in use: $_m0 -> $_m1 (delta $_d) after 3000 connections with a non-final fragment"
	if [ $_d -ge 1500 ]; then
		v 1.149 BUG "mbufs in use grew by $_d for 3000 closed connections (ns_frag leaked)"
	elif [ $_d -le 300 ]; then
		v 1.149 OK "mbufs in use grew by $_d only for 3000 closed connections"
	else
		v 1.149 SKIP "inconclusive: mbufs grew by $_d for 3000 connections"
	fi
}
chk 1.149 c149

# 1.86: RENAME with an undecodable target
c186r() {
	touch $T1/r86 || { v 1.86 SKIP "touch"; return; }
	sync; sleep 1
	_p0=$(poolinuse namei)
	[ -n "$_p0" ] || { v 1.86 SKIP "no namei pool in vmstat -m"; return; }
	s2_86 $T1 r86 100
	sleep 3
	_p1=$(poolinuse namei)
	_d=$((_p1 - _p0))
	echo "INFO namei pool in use: $_p0 -> $_p1 (delta $_d) after 100 undecodable RENAMEs"
	if [ $_d -ge 50 ]; then
		v 1.86 BUG "namei pool grew by $_d for 100 RENAMEs with a bad target (source lookup leaked)"
	elif [ $_d -le 5 ]; then
		v 1.86 OK "namei pool grew by $_d only for 100 RENAMEs with a bad target"
	else
		v 1.86 SKIP "inconclusive: namei pool grew by $_d"
	fi
}
chk 1.86 c186r

# 1.203: fake server answering MSG_DENIED to the client's LOOKUPs
c203() {
	mkdir -p $N1
	sync; sleep 2
	_m0=$(mbufinuse)
	s2_203 $N1 1500
	sleep 3
	_m1=$(mbufinuse)
	_d=$((_m1 - _m0))
	echo "INFO mbufs in use: $_m0 -> $_m1 (delta $_d) after 1500 denied LOOKUPs"
	if [ $_d -ge 750 ]; then
		v 1.203 BUG "mbufs in use grew by $_d for 1500 rejected RPCs (reply chains leaked)"
	elif [ $_d -le 150 ]; then
		v 1.203 OK "mbufs in use grew by $_d only for 1500 rejected RPCs"
	else
		v 1.203 SKIP "inconclusive: mbufs grew by $_d"
	fi
}
chk 1.203 c203
sync
finish
