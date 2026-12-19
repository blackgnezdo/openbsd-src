# 1.149: nfsrv_zapsock() must free ns_frag, the fragments of a record still
# being assembled when the TCP connection closes.  Split out of s2nfs.sh
# (S2b): in S2 the patched kernel still showed mbufs in use +2799 for 3000
# connections, probably sockets nfsd had not zapped yet when the count was
# taken (it zaps a closed connection only when it runs).  Now:
#   - every count waits until "mbufs in use" is stable (3 readings 2 s apart),
#   - a control loop sends a complete NULL call instead of a non-final
#     fragment, before and after the fragment loop,
#   - the verdict uses excess = delta(fragments) - mean(delta(control)).
# BUG: excess >= 0.5 per connection (stock leaks about 1-2 mbufs each), OK:
# excess <= 0.1 per connection.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.149"
info
buildprogs
s1_clean
nfs_server_fs 16 -b 8192 -f 1024 || { fail "server filesystem"; finish; exit 1; }
nfs_daemons
nfs_export $T1 || { fail "export of $T1"; finish; exit 1; }

c149() {
	_n=3000
	sync
	s2_149 100 full > /dev/null 2>&1		# warm up: first connections allocate
	_m0=$(mbufstable)
	s2_149 $_n full > /tmp/c149.c1 2>&1
	_m1=$(mbufstable)
	s2_149 $_n frag > /tmp/c149.f 2>&1
	_m2=$(mbufstable)
	s2_149 $_n full > /tmp/c149.c2 2>&1
	_m3=$(mbufstable)
	cat /tmp/c149.c1 /tmp/c149.f /tmp/c149.c2
	_c1=$((_m1 - _m0)); _f=$((_m2 - _m1)); _c2=$((_m3 - _m2))
	_ex=$((_f - (_c1 + _c2) / 2))
	echo "INFO mbufs in use (stable): $_m0 -> control $_m1 (+$_c1) -> fragments $_m2 (+$_f) -> control $_m3 (+$_c2); excess $_ex for $_n connections"
	echo "INFO netstat -m: $(netstat -m | grep -E 'mbufs in use|mbuf clusters' | tr '\n' ';')"
	if [ $_ex -ge $((_n / 2)) ]; then
		v 1.149 BUG "fragment loop left $_ex more mbufs in use than the control for $_n closed connections (ns_frag leaked; fragments +$_f, control +$_c1/+$_c2)"
	elif [ $_ex -le $((_n / 10)) ]; then
		v 1.149 OK "fragment loop left $_ex more mbufs than the control for $_n closed connections (fragments +$_f, control +$_c1/+$_c2)"
	else
		v 1.149 SKIP "inconclusive: excess $_ex mbufs (fragments +$_f, control +$_c1/+$_c2)"
	fi
}
chk 1.149 c149
sync
finish
