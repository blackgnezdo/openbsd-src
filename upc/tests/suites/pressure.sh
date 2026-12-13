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
	( n=0; while :; do
		say "ps $(ps -axmo pid,rss,wchan,comm | awk 'NR>1 && (NR<=6 || /memhog|tail|vmstat|sleep/)' | tr -s ' ' | tr '\n' ';')"
		[ -n "$PR_SWAP" ] && say "swap $(swapctl -lk | awk 'NR>1 {print $3"K used of "$2"K"}' | tr '\n' ' ') $(uvmx 2>&1 | tr '\n' ' ')"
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
