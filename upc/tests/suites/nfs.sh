# Plan item 3h: loopback nfs (server exports the FFS on sd1a) with
# vfs.nfs.upcenable=1 (LOGICAL) and then 0 (buffer cache): fsx, warmread,
# redirty and truncmap with remount-and-verify, upc_bench with the matching
# coherence, then regress/sys/ffs/nfs.
. /root/upc/lib.sh
: ${NFS_MODES:="1 0"} ${STRESS_T:=90} ${FSX_N:=10000} ${SEED:=1}
N=/mnt/n
MD=/var/tmp/upcmodel
say "BEGIN nfs modes='$NFS_MODES'"
info
buildprogs
mkfs1; mnt
echo "$M -maproot=root 127.0.0.1" > /etc/exports
rcctl -f start portmap >/dev/null; rcctl -f start mountd >/dev/null; rcctl -f start nfsd >/dev/null
for i in $(jot 100); do mount | grep -q "$M .*NFS exported" && break; sleep .2; done
mount | grep -q "$M .*NFS exported" || fail "export of $M"
mkdir -p $N
nmnt() { mount -t nfs -o tcp 127.0.0.1:$M $N || { fail "mount_nfs"; return 1; }; }
for mode in $NFS_MODES; do
	if ! nfsupc $mode; then
		if [ $mode = 0 ]; then say "no vfs.nfs.upcenable: stock nfs (buffer cache)"
		else fail "set vfs.nfs.upcenable=$mode"; continue; fi
	fi
	coh=nfs-buffer; [ $mode = 1 ] && coh=nfs-logical
	say "MODE upcenable=$mode ($coh)"
	nmnt || continue
	d=$N/m$mode; mkdir -p $d; rm -rf $MD; mkdir -p $MD
	i=0; pids=
	while [ $i -lt 4 ]; do
		$T/fsx -q -N $FSX_N -S $((SEED + i)) -P /tmp $d/fsx.$i > /tmp/fsxn.$i 2>&1 & pids="$pids $!"; i=$((i+1))
	done
	i=0; for p in $pids; do wait $p && say "PASS nfs$mode fsx.$i" || { fail "nfs$mode fsx.$i"; tail -25 /tmp/fsxn.$i; }; i=$((i+1)); done
	run nfs$mode-warmread warmread -t $STRESS_T -j 8 -s $SEED -T rw $d
	run nfs$mode-warmread-trunc warmread -t $STRESS_T -j 8 -s $SEED -T trunc $d
	run nfs$mode-redirty redirty -t $STRESS_T -j 4 -s $SEED -M $MD/redirty.model $d
	run nfs$mode-truncmap truncmap -t $STRESS_T -j 4 -s $SEED -K -M $MD $d
	umount $N || fail "umount nfs"
	nmnt || continue
	run nfs$mode-redirty-R redirty -R -M $MD/redirty.model $d
	run nfs$mode-truncmap-R truncmap -R -M $MD $d
	(cd /usr/src/regress/sys/kern/upc_bench && make REGRESS_TMPDIR=$d COHERENCE=$coh regress) > /tmp/ub.out 2>&1 &&
	    say "PASS nfs$mode upc_bench" || { fail "nfs$mode upc_bench"; tail -30 /tmp/ub.out; }
	umount $N || fail "umount nfs"
done
rcctl -f stop nfsd >/dev/null; pkill mountd; rcctl -f stop portmap >/dev/null
umnt
(cd /usr/src/regress/sys/ffs/nfs && make regress) > /tmp/rn.out 2>&1 && say "PASS regress sys/ffs/nfs" ||
    { fail "regress sys/ffs/nfs"; grep -E "^not ok|FAIL" /tmp/rn.out | head -20; tail -20 /tmp/rn.out; }
finish
