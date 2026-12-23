# x.2: ffs_checkrange() must reject inode cg * fs_ipg + cg_initediblk, the
# first inode lazy UFS2 initialization has not written yet.
# A fresh UFS2 on vnd0 over a file gets one regular file ("secret"); with the
# filesystem unmounted, progs/s5_x2 copies its dinode into the never
# initialized slot cg_initediblk of group 0, with a chosen generation.  The
# filesystem is mounted read-only and fhopen() names that slot by file handle
# (ffs_fhtovp: ffs_checkrange, then ffs_vget).
#   stock:   the handle opens and reads the secret file's data -> BUG
#   patched: ESTALE -> OK
# KASAN would not see this: the planted inode is ordinary bytes in a valid
# buffer.  The verdict is what fhopen() returns.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
. /root/upc/s3lib.sh
. /root/upc/s4lib.sh
say "BEGIN s5px2"
info
buildprogs

cx2() {
	short_img 8 -O 2 || { v x.2 SKIP "filesystem setup"; plain_down; return; }
	mount /dev/vnd0a $VM || { v x.2 SKIP "mount of the new filesystem"; plain_down; return; }
	echo "x2-secret-data" > $VM/secret
	_si=$(ls -i $VM/secret | awk '{print $1}')
	umount $VM || { v x.2 SKIP "umount"; plain_down; return; }
	s5_x2 plant /dev/rvnd0a $_si 0x5a5a1234 > /tmp/cx2.plant 2>&1
	cat /tmp/cx2.plant
	_ino=$(sed -n 's/^PREP ino=\([0-9][0-9]*\).*/\1/p' /tmp/cx2.plant | head -1)
	[ -n "$_ino" ] || { plain_down; return; }
	mount -r /dev/vnd0a $VM || { v x.2 SKIP "read-only mount after planting"; plain_down; return; }
	s5_x2 test $VM $_ino 0x5a5a1234 x2-secret-data
	plain_down
}
chk x.2 cx2
sync
finish
