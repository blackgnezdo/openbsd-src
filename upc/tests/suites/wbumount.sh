# What happens to dirty pages that cannot be written when the filesystem is
# unmounted: FFS on vnd1 backed by a full mfs; write a 4MB file, sync, umount;
# then free the backing space, fsck, remount, and inspect the file.
. /root/upc/lib.sh
BK=/mnt/back
say "BEGIN wbumount"
info
mkdir -p $BK $M
mount_mfs -s 96m swap $BK || { fail mount_mfs; finish; exit 1; }
dd if=/dev/zero of=$BK/vnd.img bs=1m count=0 seek=64 2>/dev/null
vnconfig vnd1 $BK/vnd.img
printf 'a a\n\n\n\nw\nq\n' | disklabel -E vnd1 >/dev/null 2>&1
newfs -q /dev/rvnd1a >/dev/null
mount /dev/vnd1a $M || { fail "mount vnd1a"; finish; exit 1; }
dd if=/dev/zero of=$BK/filler bs=64k 2>/dev/null; dd if=/dev/zero of=$BK/filler2 bs=512 2>/dev/null
say "backing: $(df -k $BK | tail -1)"
jot -b UPCSTUCK 524288 > /tmp/pat; ls -l /tmp/pat | sed 's/^/  /'
dd if=/tmp/pat of=$M/stuck bs=64k 2>&1 | tail -1 | sed 's/^/  dd: /'
sync; sleep 2
say "before umount: $(ls -l $M/stuck)"
dmesg | tail -3 | sed 's/^/  dmesg: /'
( umount $M; echo $? > /tmp/um.rc ) & up=$!; i=0
while kill -0 $up 2>/dev/null && [ $i -lt 120 ]; do sleep 1; i=$((i+1)); done
kill -0 $up 2>/dev/null && { fail "umount hung 120s"; umount -f $M; sleep 3; }
say "umount rc=$(cat /tmp/um.rc 2>/dev/null) after ${i}s"
dmesg | tail -5 | sed 's/^/  dmesg: /'
rm -f $BK/filler $BK/filler2
say "space freed: $(df -k $BK | tail -1)"
fsck_ffs -fy /dev/rvnd1a 2>&1 | tail -6 | sed 's/^/  fsck: /'
mount /dev/vnd1a $M || fail "remount"
say "after remount: $(ls -l $M/stuck 2>&1)"
if cmp -s /tmp/pat $M/stuck; then say "stuck file intact (all data reached disk)"
else
	say "stuck file differs: $(cmp /tmp/pat $M/stuck 2>&1 | head -1)"
	say "  zero bytes in file: $(tr -d '\000' < $M/stuck | wc -c) non-zero of $(wc -c < $M/stuck)"
fi
umount $M; vnconfig -u vnd1; umount $BK
finish
