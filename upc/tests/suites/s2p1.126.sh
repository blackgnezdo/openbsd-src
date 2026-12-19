# 1.126: softraid must count member writes (v_numoutput of the chunk vnode)
# when it submits them, not when it allocates the ccbs.  A ccb that is
# prepared and never submitted (a colliding write that is requeued after the
# first one failed) leaves v_numoutput > 0 forever and closing the chunk
# (bioctl -d) sleeps in vwaitforoutput.
# RAID1 of vnd0 (file on a FFS on sd1a, marked uappnd while the writers run so
# that every write to that chunk fails) and vnd1 (file in /var/tmp/s1).  Four
# dd processes write the same range of the volume at once, so that writes
# collide.  Probabilistic: S2LOOP seconds (default 120), one failure per
# volume.  A hung "bioctl -d" is the BUG outcome; no hang is OK (on S0 that
# may mean the race was not hit).
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.126"
info
buildprogs
: ${S2LOOP:=120}

c126() {
	[ -c /dev/bio ] || { v 1.126 SKIP "no /dev/bio"; return; }
	s1_clean
	host_up || { v 1.126 SKIP "host filesystem"; return; }
	dd if=/dev/zero of=$HM/c0 bs=1m count=12 2>/dev/null &&
	dd if=/dev/zero of=$IMGD/c1 bs=1m count=12 2>/dev/null &&
	vnconfig vnd0 $HM/c0 && vnconfig vnd1 $IMGD/c1 &&
	raid_label_vnd vnd0 && raid_label_vnd vnd1 || { v 1.126 SKIP "chunk setup"; return; }
	_t0=$(date +%s); _i=0; _nf=0
	while [ $(( $(date +%s) - _t0 )) -lt $S2LOOP ]; do
		chflags nouappnd $HM/c0 >/dev/null 2>&1
		for _d in vnd0 vnd1; do dd if=/dev/zero of=/dev/r${_d}a bs=1m count=1 2>/dev/null; done
		raid_create /dev/vnd0a /dev/vnd1a || {
			_nf=$((_nf + 1))
			echo "INFO create failed: $(tr '\n' ' ' < /tmp/raid.out)"
			[ $_nf -ge 3 ] && { v 1.126 SKIP "bioctl -c failed $_nf times: $(tr '\n' ' ' < /tmp/raid.out)"; return; }
			continue
		}
		chflags uappnd $HM/c0
		_k=0
		while [ $_k -lt 4 ]; do
			( dd if=/dev/zero of=/dev/r${RVOL}c bs=64k count=60 >/dev/null 2>&1 & )
			_k=$((_k + 1))
		done
		sleep 2
		chflags nouappnd $HM/c0
		pkill -x dd >/dev/null 2>&1
		sleep 1
		timed 30 bioctl -d $RVOL
		if [ $? = 124 ]; then
			echo "INFO bioctl -d $RVOL did not return in 30 s; $(ps -axk -o pid,wchan,comm | grep -E 'bioctl|vwait|vflush|biowait' | tr '\n' ';')"
			v 1.126 BUG "bioctl -d hung after $_i clean cycles (chunk v_numoutput stuck above 0)"
			return
		fi
		_i=$((_i + 1))
		[ $((_i % 10)) = 0 ] && say "cycles: $_i"
	done
	v 1.126 OK "$_i failing-chunk cycles with colliding writes, bioctl -d always returned (race may not have been hit)"
}
chk 1.126 c126
chflags nouappnd $HM/c0 >/dev/null 2>&1
sync
finish
