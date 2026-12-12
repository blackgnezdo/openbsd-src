# U3 repro: close of an NFS file that was unlinked while open (sillyrename),
# the last reference dropping in nfs_inactive, with vfs.nfs.upcenable=$NFS_MODE.
. /root/upc/lib.sh
: ${NFS_MODE:=1}
N=/mnt/n
say "BEGIN nfssilly upcenable=$NFS_MODE"
info
mkfs1; mnt
echo "$M -maproot=root 127.0.0.1" > /etc/exports
rcctl -f start portmap >/dev/null; rcctl -f start mountd >/dev/null; rcctl -f start nfsd >/dev/null
for i in $(jot 100); do mount | grep -q "$M .*NFS exported" && break; sleep .2; done
buildprogs
nfsupc $NFS_MODE || fail "set vfs.nfs.upcenable=$NFS_MODE"
mkdir -p $N; mount -t nfs -o tcp 127.0.0.1:$M $N || { fail mount_nfs; finish; exit 1; }
say "case 1: write 256K, unlink while open, close"
exec 3>$N/silly1
dd if=/dev/zero bs=64k count=4 >&3 2>/dev/null
rm $N/silly1; ls -a $N | grep nfs | sed 's/^/  /'
exec 3>&-
say "case 1 survived"
say "case 2: existing file, read, unlink while open, close"
dd if=/dev/zero of=$N/silly2 bs=64k count=4 2>/dev/null
exec 3<$N/silly2
dd bs=64k <&3 >/dev/null 2>&1
rm $N/silly2
exec 3<&-
say "case 2 survived"
umount $N
finish
