# 1.80: outstanding transfers to a swap file are bounded (swd_maxactive).
# Run it with a small guest (batch-S2.sh passes --mem 256M and --disk 700).
# A swap file on a FFS on sd1a is enabled, progs/s2_hog maps 1.3 x physical
# memory and walks it twice, so the pagedaemon writes to the file.  A sampler
# reads the "swp vnd" pool (stock allocates one vndbuf per queued transfer
# and queues without bound; patched has no such pool, it has a per-file
# kthread "swfile" and reserves swd_maxactive (8) transfers) and the swap
# usage.
#   BUG   stock pool item count went above 8, or the hog / swapctl -d stalled
#   OK    patched layout (the "swp vnd" pool never appears in vmstat -m, which
#         lists a pool only after its first use; swfile thread) and the hog
#         and swapctl -d finished
#   SKIP  stock layout whose pool never passed 8 (not enough pressure), or no
#         paging to the file at all
# The real bug (the pagedaemon sleeping in pool_get/VOP_BMAP) needs extreme
# pressure and is not triggered here.
. /root/upc/lib.sh
. /root/upc/s1lib.sh
. /root/upc/s2lib.sh
say "BEGIN s2p1.80"
info
buildprogs

sampler() {
	_mx=0; _su=0
	while [ ! -f /tmp/s2.stop ]; do
		_n=$(poolinuse "swp vnd")
		[ -n "$_n" ] && [ "$_n" -gt "$_mx" ] && _mx=$_n
		_u=$(swapctl -l 2>/dev/null | awk -v f=$HM/swap '$1 == f {print $3; exit}')
		[ -n "$_u" ] && [ "$_u" -gt "$_su" ] && _su=$_u
		echo "$_mx $_su" > /tmp/s2.samples
		sleep .3
	done
}

c180() {
	_pm=$(( $(sysctl -n hw.physmem) / 1048576 ))
	[ $_pm -le 700 ] || { v 1.80 SKIP "guest has $_pm MB: run with --mem 256M"; return; }
	s1_clean
	lbl sd1 "" && newfs -q /dev/rsd1a >/dev/null && mount /dev/sd1a $HM || { v 1.80 SKIP "no filesystem on sd1a"; return; }
	_sw=$((_pm * 3 / 2))
	dd if=/dev/zero of=$HM/swap bs=1m count=$_sw 2>/dev/null
	chmod 600 $HM/swap
	swapctl -a $HM/swap > /tmp/swapa.out 2>&1 || { v 1.80 SKIP "swapctl -a failed: $(tr '\n' ' ' < /tmp/swapa.out)"; return; }
	_kt=$(ps -axk 2>/dev/null | grep -c '[s]wfile')
	# vmstat -m lists a pool only after its first use: "absent" here says
	# nothing (S2 S0 run), the layout is decided by what the sampler sees
	echo "INFO physmem $_pm MB, swap file $_sw MB, swfile kthreads: $_kt, 'swp vnd' in vmstat -m before the hog: $(poolinuse 'swp vnd')"
	rm -f /tmp/s2.stop /tmp/s2.samples
	sampler &
	_sp=$!
	_hog=$((_pm * 13 / 10))
	dd if=/dev/zero of=$HM/io bs=64k count=3000 2>/dev/null &
	timed 240 s2_hog $_hog 2
	_trc=$?
	if [ $_trc = 124 ]; then _hrc=124; else _hrc=$(cat /tmp/timed.rc); fi
	cat /tmp/timed.out
	touch /tmp/s2.stop
	wait $_sp
	_mx=0; _su=0
	[ -f /tmp/s2.samples ] && read _mx _su < /tmp/s2.samples
	echo "INFO hog rc $_hrc; max 'swp vnd' items in use $_mx; max swap file usage $_su KB"
	[ "$_hrc" = 124 ] && pkill -9 -x s2_hog
	timed 60 swapctl -d $HM/swap
	_drc=$?
	[ $_drc = 124 ] && echo "INFO swapctl -d did not return in 60 s"
	if [ "$_hrc" = 124 ]; then
		v 1.80 BUG "the memory hog stalled for 240 s with the swap file active"
	elif [ $_drc = 124 ]; then
		v 1.80 BUG "swapctl -d of the swap file did not return"
	elif [ "$_hrc" != 0 ]; then
		v 1.80 BUG "the hog saw wrong data or died (rc $_hrc)"
	elif [ -z "$_su" ] || [ "$_su" = 0 ]; then
		v 1.80 SKIP "no paging to the swap file happened (hog $_hog MB, physmem $_pm MB)"
	elif [ "$_mx" = 0 ]; then
		if [ "$_kt" -gt 0 ]; then
			v 1.80 OK "no 'swp vnd' pool ever listed, per-file swfile thread present, hog and swapctl -d finished (swap usage $_su KB)"
		else
			v 1.80 SKIP "no 'swp vnd' pool and no swfile thread seen"
		fi
	elif [ "$_mx" -gt 8 ]; then
		v 1.80 BUG "stock swap file queue: up to $_mx transfer buffers outstanding on a file limited to 8 active (swap usage $_su KB)"
	else
		v 1.80 SKIP "stock layout but at most $_mx transfers outstanding: the unbounded queue was not provoked"
	fi
}
chk 1.80 c180
umount $HM >/dev/null 2>&1
sync
finish
