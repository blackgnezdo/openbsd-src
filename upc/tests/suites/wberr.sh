# Plan item 3e: FFS on vnd1 whose backing file sits on a small mfs; fill the
# mfs so writeback fails, check fsync/msync error reporting, free space,
# check the retried pages, then leave pages stuck dirty and umount.
. /root/upc/lib.sh
: ${WB_MFS:=96m} ${WB_VND:=64}
BK=/mnt/back
MD=/var/tmp/upcmodel
say "BEGIN wberr mfs=$WB_MFS vnd=${WB_VND}M"
info
buildprogs
mkdir -p $BK $M; rm -rf $MD; mkdir -p $MD
mount_mfs -s $WB_MFS swap $BK || { fail mount_mfs; finish; exit 1; }
dd if=/dev/zero of=$BK/vnd.img bs=1m count=0 seek=$WB_VND 2>/dev/null
vnconfig vnd1 $BK/vnd.img || fail vnconfig
printf 'a a\n\n\n\nw\nq\n' | disklabel -E vnd1 >/dev/null 2>&1
newfs -q /dev/rvnd1a >/dev/null || fail "newfs vnd1a"
mount /dev/vnd1a $M || { fail "mount vnd1a"; finish; exit 1; }
run wberr-P wberr -P -M $MD $M
fill() { dd if=/dev/zero of=$BK/filler bs=64k 2>/dev/null; dd if=/dev/zero of=$BK/filler2 bs=512 2>/dev/null; say "backing mfs: $(df -k $BK | tail -1)"; }
fill
run wberr-E wberr -E -M $MD $M
rm -f $BK/filler $BK/filler2
say "space freed: $(df -k $BK | tail -1)"
run wberr-F wberr -F -M $MD $M
# Stuck dirty pages at umount: fill again, dirty new blocks, umount.
fill
dd if=/dev/urandom of=$M/stuck bs=64k count=64 2>/dev/null
say "umount with stuck dirty pages (watch for hang)"
( umount $M; echo "umount rc=$?" > /tmp/umount.rc ) &
up=$!; i=0
while kill -0 $up 2>/dev/null && [ $i -lt 180 ]; do sleep 1; i=$((i+1)); done
if kill -0 $up 2>/dev/null; then
	fail "umount still running after 180s (stuck dirty pages)"; ps -axl | grep -E "umount|syncer|upc" | sed 's/^/  /'
	umount -f $M; sleep 5
else
	say "$(cat /tmp/umount.rc) after ${i}s"
fi
mount | grep -q " $M " && { umount -f $M || fail "umount -f"; }
rm -f $BK/filler $BK/filler2
vnconfig -u vnd1 || fail "vnconfig -u"
umount $BK || fail "umount mfs"
finish
