# 1.81: raw (B_RAW) NFS I/O must not be counted in the buffer cache statistics.
# Swap on a file on a loopback NFS mount (server FFS on sd1a); progs/s2_hog
# forces paging; progs/s2_bcs reads pendingreads/pendingwrites of
# sysctl vfs.generic.bcachestat before and after.  Stock nfs_doio() counts
# every swap request and biodone() never uncounts a B_RAW buf: the counters
# stay up by about one per request.  Patched: unchanged.
# Run with a small guest (batch-S2.sh passes --mem 256M and --disk 700).  Swap
# over loopback NFS can deadlock under memory pressure on either kernel: that
# shows up as the hog timing out (reported as SKIP, not BUG) or an upcrun HANG.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.81"
info
buildprogs

c181() {
	_pm=$(( $(sysctl -n hw.physmem) / 1048576 ))
	[ $_pm -le 700 ] || { v 1.81 SKIP "guest has $_pm MB: run with --mem 256M"; return; }
	s1_clean
	lbl sd1 "" && newfs -q /dev/rsd1a >/dev/null && mount /dev/sd1a $T1 || { v 1.81 SKIP "no filesystem on sd1a"; return; }
	nfs_daemons
	nfs_export $T1 || { v 1.81 SKIP "export of $T1"; return; }
	mount_nfs -3 -T 127.0.0.1:$T1 $N1 || { v 1.81 SKIP "mount_nfs failed"; return; }
	_sw=$((_pm * 3 / 2))
	dd if=/dev/zero of=$N1/swap bs=1m count=$_sw 2>/dev/null
	chmod 600 $N1/swap
	sync; sleep 3
	_b0=$(s2_bcs)
	swapctl -a $N1/swap > /tmp/swapa.out 2>&1 || { v 1.81 SKIP "swapctl -a on the NFS file failed: $(tr '\n' ' ' < /tmp/swapa.out)"; return; }
	_hog=$((_pm * 13 / 10))
	rm -f /tmp/s2.stop /tmp/s2.su
	swapsampler $N1/swap &
	_sp=$!
	timed 240 s2_hog $_hog 2
	_trc=$?
	if [ $_trc = 124 ]; then _hrc=124; else _hrc=$(cat /tmp/timed.rc); fi
	cat /tmp/timed.out
	[ "$_hrc" = 124 ] && pkill -9 -x s2_hog
	touch /tmp/s2.stop
	wait $_sp
	_u=0
	[ -f /tmp/s2.su ] && _u=$(cat /tmp/s2.su)
	timed 60 swapctl -d $N1/swap
	_drc=$?
	sync; sleep 5
	_b1=$(s2_bcs)
	_pr0=${_b0#*pendingreads=}; _pr0=${_pr0%% *}
	_pw0=${_b0#*pendingwrites=}; _pw0=${_pw0%% *}
	_pr1=${_b1#*pendingreads=}; _pr1=${_pr1%% *}
	_pw1=${_b1#*pendingwrites=}; _pw1=${_pw1%% *}
	echo "INFO before: $_b0"
	echo "INFO after:  $_b1"
	echo "INFO hog rc $_hrc, swapctl -d rc $_drc, highest swap usage $_u KB"
	_dr=$((_pr1 - _pr0)); _dw=$((_pw1 - _pw0))
	if [ "$_hrc" = 124 ] || [ $_drc = 124 ]; then
		v 1.81 SKIP "hog or swapctl -d stalled (swap over loopback NFS under pressure)"
	elif [ "${_u:-0}" -lt 1024 ]; then
		v 1.81 SKIP "no paging to the NFS swap file seen (highest usage ${_u:-0} KB)"
	elif [ $_dr -ge 8 ] || [ $_dw -ge 8 ]; then
		v 1.81 BUG "pendingreads +$_dr, pendingwrites +$_dw after NFS swap I/O quiesced (raw requests counted, never uncounted)"
	elif [ $_dr -le 1 ] && [ $_dw -le 1 ]; then
		v 1.81 OK "pendingreads +$_dr, pendingwrites +$_dw after NFS swap I/O quiesced"
	else
		v 1.81 SKIP "inconclusive: pendingreads +$_dr, pendingwrites +$_dw"
	fi
}
chk 1.81 c181
umount $N1 >/dev/null 2>&1
umount $T1 >/dev/null 2>&1
sync
finish
