# Plan item 3g: no swap, dirty-heavy writers on sd1a plus an anonymous hog.
. /root/upc/lib.sh
: ${PR_T:=600} ${PR_J:=4} ${PR_Z:=192}
say "BEGIN pressure t=$PR_T j=$PR_J z=${PR_Z}M swap=${PR_SWAP:-off}"
info
buildprogs
swapctl -l | sed 's/^/  /'
if [ -n "$PR_SWAP" ]; then
	# swap-on control: page to sd0b instead of running out
	disklabel sd0 | grep -E '^ +b:' | sed 's/^/  /'
	swapctl -a /dev/sd0b && say "swap on /dev/sd0b" || fail "swapctl -a /dev/sd0b"
	swapctl -l | sed 's/^/  /'
else
	for d in $(swapctl -l | awk 'NR>1 && $1 ~ /^\/dev/ {print $1}'); do swapctl -d $d && say "swap off $d"; done
fi
mkfs1; mnt
vmstat -s > /tmp/vmstat.before
memhog -H ${PR_M:+-m $PR_M} -t $PR_T > /tmp/hog.out 2>&1 &
hp=$!
( while :; do say "hb $(vmstat | tail -1)"; sleep 30; done ) &
hb=$!
if [ -n "$PR_PS" ]; then
	# sampler: memhog and top-RSS processes, and each new kill, every 5 s
	[ -n "$PR_WCHAN" ] && say "wmesg probe: $($B/wmesg 2>&1 | wc -l | tr -d ' ') sleeping threads: $($B/wmesg 2>&1 | awk '{print $4}' | sort | uniq -c | sort -rn | awk '{printf "%s=%s ", $2, $1}')"
	( n=0; wd=0; while :; do
		say "ps $(ps -axmo pid,rss,wchan,comm | awk 'NR>1 && (NR<=6 || /memhog|tail|vmstat|sleep/)' | tr -s ' ' | tr '\n' ';')"
		[ -n "$PR_SWAP" ] && say "swap $(swapctl -lk | awk 'NR>1 {print $3"K used of "$2"K"}' | tr '\n' ' ') $(uvmx 2>&1 | tr '\n' ' ')"
		if [ -n "$PR_WCHAN" ]; then
			# full sleep messages (wmesg reads p_wmesg through kvm;
			# ps cuts them to 7 characters)
			date +%T >> /tmp/psk.log; ps -axko pid,rss,wchan,comm >> /tmp/psk.log
			$B/wmesg > /tmp/wm.cur 2>&1
			say "ps wq $(awk '$4 ~ /^(flt_noram1|fltamapcopy|upc_page)$/ {bad++} $4 ~ /^(flt_noram3|flt_noamap|flt_pmfail[12])$/ {good++} $4 ~ /^(flt|upc_page$|uvm_wait|pdaemon)/ {c[$4]++; t = t $1 ":" $3 ":" $4 " "} END {printf "old3=%d new=%d |", bad, good; for (k in c) printf " %s=%d", k, c[k]; printf " | %s", t}' /tmp/wm.cur)"
			grep -qE 'kvm|wmesg:' /tmp/wm.cur && say "wmesg error: $(head -1 /tmp/wm.cur)"
			if [ $wd -lt 3 ] && awk '$4 == "upc_page" && $3 ~ /^(cleaner|update|upc|pagedaemon|aiodoned)/ {cl++} $4 ~ /^(flt|fltamapcopy)/ {f++} END {exit !(cl && f)}' /tmp/wm.cur; then
				wd=$((wd + 1))
				say "WANTDDB $wd: cleaner/syncer in upc_page while faults wait"
				sed 's/^/  wmesg /' /tmp/wm.cur
				ps -axko pid,rss,wchan,comm | sed 's/^/  psk /'
				sleep 20	# the host breaks into ddb on WANTDDB
			fi
		fi
		k=$(dmesg | grep -c 'killed: out of swap')
		[ $k -gt $n ] && { dmesg | grep 'killed: out of swap' | tail -$((k - n)) | while read l; do say "KILL $l"; done; n=$k; }
		sleep 5
	done ) &
	ps_pid=$!
fi
run memhog-W memhog -W -t $PR_T -j $PR_J -z $PR_Z $M
kill $hp $hb $ps_pid 2>/dev/null; wait $hp; say "hog: $(tail -1 /tmp/hog.out)"
dmesg | grep -iE "out of memory|killed|oom|uvm_fault" | tail -5 | sed 's/^/  /'
vmstat -s > /tmp/vmstat.after
diff /tmp/vmstat.before /tmp/vmstat.after | grep -iE "file|dirty|writeback|free" | sed 's/^/  vmstat /'
remount
umnt
finish
