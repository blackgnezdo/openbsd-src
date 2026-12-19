# 1.84: NFSv2 CREATE of a fifo whose VOP_MKNOD fails (server out of inodes).  A
# stock kernel frees the pathname buffer twice (BUG outcome: a panic from the
# namei pool or a vnode reference count, or silent corruption).  Patched: the
# client gets ENOSPC and the server carries on.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
say "BEGIN s1p1.84"
info
buildprogs
s1_clean
# 4M, one inode block per group: about 60 free inodes
nfs_server_fs 4 -b 8192 -f 1024 -i 1048576 -m 0 || { fail "server filesystem"; finish; exit 1; }
nfs_daemons
nfs_export $T1 || { fail "export of $T1"; finish; exit 1; }
c184() {
	mount_nfs -2 -T 127.0.0.1:$T1 $N1 || { v 1.84 SKIP "mount_nfs -2 failed"; return; }
	echo "INFO $(mount | grep " on $N1 ")"
	mkfifo $N1/ctl84 2>/tmp/c184.ctl || { v 1.84 SKIP "control mkfifo over NFSv2 failed: $(cat /tmp/c184.ctl)"; return; }
	_n=0
	while [ $_n -lt 5000 ] && touch $T1/x$_n 2>/dev/null; do _n=$((_n + 1)); done
	echo "INFO server out of inodes after $_n files ($(df -i $T1 | tail -1))"
	[ $_n -gt 0 ] || { v 1.84 SKIP "could not create files on the server"; return; }
	echo "INFO about to mkfifo on the NFSv2 client with the server out of inodes"
	mkfifo $N1/ff84 2>/tmp/c184.err; _rc=$?
	echo "INFO mkfifo rc $_rc: $(cat /tmp/c184.err)"
	ls $N1 > /dev/null 2>&1 || { v 1.84 BUG "the NFS mount stopped answering after the failed mkfifo"; return; }
	if [ $_rc = 0 ]; then
		v 1.84 SKIP "mkfifo succeeded although the server is out of inodes"
	elif grep -q 'No space' /tmp/c184.err; then
		v 1.84 OK "mkfifo failed with ENOSPC and the server carries on"
	else
		v 1.84 SKIP "mkfifo failed: $(cat /tmp/c184.err)"
	fi
}
# A redirection that fails on the special builtin ":" exits the shell, so the
# inode-filling loop uses touch (S1: "no verdict line (exit 1)").
chk 1.84 c184
umount $N1 >/dev/null 2>&1
case "$_l" in
*"1.84 OK"*)	umount $T1 >/dev/null 2>&1; vnconfig -u vnd0 >/dev/null 2>&1 ;;
esac
sync
finish
