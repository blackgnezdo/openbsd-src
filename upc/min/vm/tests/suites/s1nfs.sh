# NFSv3 loopback: 1.25 (error mapping through a real client) and 1.83 (leaked
# leaf vnode of a GUARDED create, request sent by hand).  The exported
# filesystem is an FFS on vnd0 over a file in /var/tmp/s1, not sd1.
# On a stock kernel 1.83 leaves a vnode locked: the exported filesystem stays
# mounted (EBUSY) and the suite ends without unmounting it.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
say "BEGIN s1nfs"
info
buildprogs
s1_clean
nfs_server_fs 16 -b 8192 -f 1024 || { fail "server filesystem"; finish; exit 1; }
nfs_daemons
nfs_export $T1 || { fail "export of $T1"; finish; exit 1; }

# 1.25
c125() {
	mount_nfs -3 -T 127.0.0.1:$T1 $N1 || { v 1.25 SKIP "mount_nfs -3 failed"; return; }
	echo "INFO $(mount | grep " on $N1 ")"
	mkdir $N1/t25 && s1_nfs25 $N1/t25
	umount $N1 >/dev/null 2>&1
}
chk 1.25 c125

# 1.83
c183() {
	# control: with nothing special done the exported filesystem unmounts
	umount $T1 > /tmp/c183.ctl 2>&1 || { v 1.83 SKIP "control: umount of the exported fs fails before the test ($(tr '\n' ' ' < /tmp/c183.ctl))"; return; }
	mount /dev/vnd0a $T1 || { v 1.83 SKIP "remount"; return; }
	nfs_export $T1 || { v 1.83 SKIP "re-export"; return; }
	: > $T1/g83
	sync
	s1_nfs83 $T1 g83 > /tmp/c183.rpc 2>&1; _rc=$?
	cat /tmp/c183.rpc
	_st=$(sed -n 's/^INFO nfs3 create status //p' /tmp/c183.rpc)
	if [ $_rc != 0 ] || [ -z "$_st" ]; then v 1.83 SKIP "NFS CREATE request failed: $(tr '\n' ' ' < /tmp/c183.rpc)"; return; fi
	if [ "$_st" != 17 ]; then v 1.83 SKIP "CREATE GUARDED of an existing file returned status $_st, expected 17 (EXIST)"; return; fi
	sleep 1
	umount $T1 > /tmp/c183.um 2>&1; _urc=$?
	echo "INFO umount of the exported fs after the guarded create: rc $_urc $(tr '\n' ' ' < /tmp/c183.um)"
	if [ $_urc = 0 ]; then
		v 1.83 OK "guarded create of an existing file answered EXIST and the exported filesystem unmounts"
	else
		v 1.83 BUG "guarded create answered EXIST but the exported filesystem cannot be unmounted ($(tr '\n' ' ' < /tmp/c183.um)): the leaf vnode was leaked"
	fi
}
chk 1.83 c183
case "$_l" in
*"1.83 OK"*)	vnconfig -u vnd0 >/dev/null 2>&1 ;;
*)		say "1.83: leaving $T1 mounted (stock behaviour or inconclusive)" ;;
esac
sync
finish
