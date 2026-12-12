# partialprobe on FFS (sd1a) and MFS: write(2) from a partly unmapped buffer.
. /root/upc/lib.sh
say "BEGIN probe"
info
buildprogs
mkfs1; mnt
say "FFS:"; partialprobe $M 2>&1
umnt
mkdir -p $M; mount_mfs -s 64m swap $M && { say "MFS:"; partialprobe $M 2>&1; umount $M; }
finish
