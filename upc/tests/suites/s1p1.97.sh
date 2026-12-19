# 1.97: EVFILT_READ knote on an ffs file, umount -f, kevent.  A stock kernel
# takes a NULL pointer fault in filt_ufsread (BUG outcome, no S1CHK line).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
say "BEGIN s1p1.97"
info
buildprogs
s1_clean
dd if=/dev/zero of=$IMGD/k.img bs=1m count=8 2>/dev/null &&
vnconfig vnd0 $IMGD/k.img && lbl vnd0 "" &&
newfs -q /dev/rvnd0a >/dev/null && mount /dev/vnd0a $VM || { fail "setup"; finish; exit 1; }
echo data > $VM/f97
sync
chk 1.97 s1_97 $VM/f97 $VM
umount -f $VM >/dev/null 2>&1
vnconfig -u vnd0 >/dev/null 2>&1
finish
