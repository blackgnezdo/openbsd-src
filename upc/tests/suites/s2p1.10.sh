# (S2b: raid_label puts the partitions past sector 0, see s2lib.sh)
# 1.10: scsi_detach_link() must deactivate the child (sd) before it drains the
# link.  A softraid RAID1 volume (two partitions of sd1) is deleted with
# bioctl -d (scsi_detach_lun with DETACH_FORCE) while four dd processes write
# to its raw device.  Stock: scsi_link_shutdown() panics (DIAGNOSTIC) when the
# child's xs handler is still queued, or sleeps in "pendxs" forever when
# commands are pending.  Probabilistic: repeated for S2LOOP seconds (default
# 150).  A panic on S0 is the BUG outcome and leaves no S1CHK line; a hang is
# reported as BUG, no failure in the loop as OK (the race may simply not have
# been hit: on S0 that means the check did not separate the kernels).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.10"
info
buildprogs
: ${S2LOOP:=150}

c110() {
	[ -c /dev/bio ] || { v 1.10 SKIP "no softraid0"; return; }
	raid_label 12M || { v 1.10 SKIP "could not put RAID partitions on sd1"; return; }
	_t0=$(date +%s); _i=0; _nf=0
	while [ $(( $(date +%s) - _t0 )) -lt $S2LOOP ]; do
		raid_zero || { v 1.10 SKIP "the disklabel of sd1 is gone after raid_zero"; return; }
		raid_create /dev/sd1a /dev/sd1d || {
			_nf=$((_nf + 1))
			echo "INFO create failed: $(tr '\n' ' ' < /tmp/raid.out)"
			[ $_nf -ge 3 ] && { v 1.10 SKIP "bioctl -c failed $_nf times: $(tr '\n' ' ' < /tmp/raid.out)"; return; }
			bioctl -d $RVOL >/dev/null 2>&1
			continue
		}
		_k=0
		while [ $_k -lt 4 ]; do
			( dd if=/dev/zero of=/dev/r${RVOL}c bs=64k count=150 >/dev/null 2>&1 & )
			_k=$((_k + 1))
		done
		sleep .$((_i % 7 + 1))
		timed 30 bioctl -d $RVOL
		if [ $? = 124 ]; then
			echo "INFO bioctl -d $RVOL did not return in 30 s; $(ps -axk -o pid,wchan,comm | grep -E 'pendxs|bioctl|scsi' | tr '\n' ';')"
			v 1.10 BUG "bioctl -d hung after $_i clean cycles (detach waits for pending commands)"
			return
		fi
		pkill -x dd >/dev/null 2>&1
		_i=$((_i + 1))
		[ $((_i % 10)) = 0 ] && say "cycles: $_i"
		sleep 1
	done
	v 1.10 OK "$_i detach-under-load cycles without panic or hang (race may not have been hit)"
}
chk 1.10 c110
sync
finish
