# 1.210: ffs_blkfree() must reject a 64-bit block number outside the
# filesystem.  A file on a UFS2 filesystem (vnd over a file in the root
# filesystem) gets block pointer 0 moved by 2^32 blocks while the filesystem
# is unmounted (progs/s3_210).  After mounting, rm of the file frees its
# blocks through ffs_truncate() -> ffs_blkfree().
#   stock:   (u_int)bno passes as a small number, the cylinder group of
#            (2^32+k)/fpg is read beyond the device: nothing is reported
#   patched: the kernel prints "bad block ..., ino N" (dmesg)
# The verdict is the number of "bad block" lines of dmesg before and after.
# S0 could in principle panic on the bogus cylinder group; that is the BUG
# outcome too (no S1CHK line).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
say "BEGIN s3p1.210"
info
buildprogs

c1210() {
	plain_fs 16 -O 2 -b 8192 -f 1024 || { v 1.210 SKIP "UFS2 filesystem setup"; plain_down; return; }
	dd if=/dev/zero of=$VM/f210 bs=8k count=4 2>/dev/null
	sync
	_ino=$(stat -f %i $VM/f210)
	[ -n "$_ino" ] || { v 1.210 SKIP "no inode number"; plain_down; return; }
	umount $VM || { v 1.210 SKIP "umount before patching"; plain_down; return; }
	s3_210 patch /dev/rvnd0a $_ino > /tmp/c210.patch 2>&1 || { v 1.210 SKIP "patching inode $_ino: $(tr '\n' ' ' < /tmp/c210.patch)"; plain_down; return; }
	cat /tmp/c210.patch
	mount /dev/vnd0a $VM || { v 1.210 SKIP "mount of the patched filesystem"; plain_down; return; }
	_b0=$(dmesg | grep -c 'bad block')
	rm -f $VM/f210 > /tmp/c210.rm 2>&1
	echo "INFO rm: rc $? $(tr '\n' ' ' < /tmp/c210.rm)"
	sync
	sleep 1
	_b1=$(dmesg | grep -c 'bad block')
	echo "INFO dmesg 'bad block' lines: $_b0 before, $_b1 after: $(dmesg | grep 'bad block' | tail -2 | tr '\n' ';')"
	if [ "$_b1" -gt "$_b0" ]; then
		v 1.210 OK "ffs_blkfree rejected the block pointer 2^32+k with a bad block message"
	else
		v 1.210 BUG "no bad block message: ffs_blkfree accepted a block pointer 2^32 blocks outside the filesystem (truncated to u_int)"
	fi
	plain_down
}
chk 1.210 c1210
sync
finish
