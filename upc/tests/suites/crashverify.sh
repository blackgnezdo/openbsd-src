# Plan item 3c, phase 2: after the hard stop, fsck sd1a, then every record
# that a checkpointed fsync covered must be on disk.
. /root/upc/lib.sh
say "BEGIN crashverify"
info
buildprogs
fsck_ffs -fy /dev/rsd1a > /tmp/fsck.out 2>&1; say "guest fsck_ffs -fy rc=$?"; tail -8 /tmp/fsck.out | sed 's/^/  /'
mnt
run fsynclat-R fsynclat -R -J /var/tmp/fsynclat.journal $M
umnt
finish
