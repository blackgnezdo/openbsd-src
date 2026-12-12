# O4 repro: simple single-process operations on a loopback NFS file, with
# vfs.nfs.upcenable 0 then 1 (each on a fresh mount).
. /root/upc/lib.sh
N=/mnt/n
say "BEGIN nfsrw"
info
buildprogs
mkfs1; mnt
echo "$M -maproot=root 127.0.0.1" > /etc/exports
rcctl -f start portmap >/dev/null; rcctl -f start mountd >/dev/null; rcctl -f start nfsd >/dev/null
for i in $(jot 100); do mount | grep -q "$M .*NFS exported" && break; sleep .2; done
mkdir -p $N
for mode in ${NFS_MODES:-0 1}; do
	nfsupc $mode || fail "set upcenable=$mode"
	mount -t nfs -o tcp 127.0.0.1:$M $N || { fail mount_nfs; continue; }
	say "MODE $mode"
	nfsrw $N/rw.$mode 2>&1 && say "PASS nfsrw mode $mode" || fail "nfsrw mode $mode"
	for j in 1 2 8; do
		mkdir -p $N/wr$mode.$j
		warmread -t 5 -j $j -s 1 -T rw $N/wr$mode.$j > /tmp/wr 2>&1 && r=ok || r=FAIL
		say "mode $mode: warmread rw -j $j: $r $(grep -a FAIL /tmp/wr | head -1)"
	done
	$T/fsx -N 2000 -S 1 -P /tmp -R -W $N/fsxv.$mode > /tmp/fv 2>&1 && r=ok || r=FAIL
	say "mode $mode: fsx -R -W: $r"
	[ $r = ok ] || grep -aiE "error|bad|mismatch|expected|short|signal|differ" /tmp/fv | head -12 | sed 's/^/    /'
	umount $N
done
dmesg | grep -iE "nfs|upc" | tail -10 | sed 's/^/  dmesg: /'
finish
