# Swap-fill observability: memhog -H (1828 MB on 2G) + memhog -W writers
# with 1G swap on sd0b, as in the 2G swap-on pressure runs.  vmlog (from
# upc-swapfill/vmlog.c) samples vm.uvmexp every second and memhog's RSS
# is logged every second, from just before memhog starts until swap is
# 99% full or memhog ends.  Both are printed to the console at the end
# ("VMLOG ..." / "RSS ...") for the host to extract.
#   SF_UPC=1      build vmlog with -DUPC_UVMEXP -DUPC_OBS against
#                 /root/upc/extra/include (the kernel tree's uvmexp.h)
#   SF_SYSCTL     sysctl settings applied before the run
. /root/upc/lib.sh
: ${PR_T:=300} ${PR_J:=4} ${PR_Z:=192}
say "BEGIN swapfill t=$PR_T upc=${SF_UPC:-0} sysctl='${SF_SYSCTL}'"
info
buildprogs
X=/root/upc/extra
if [ -x $X/vmstat ]; then
	say "vmstat -s (kernel tree's vmstat), new lines:"
	$X/vmstat -s | grep -E 'reclaimed by pagedaemon|class minimums' | sed 's/^/  /'
	n=$($X/vmstat -s | grep -cE 'reclaimed by pagedaemon|class minimums')
	[ "$n" = 3 ] && say "vmstat -s shows the 3 new lines" || fail "vmstat -s shows $n of 3 new lines"
fi
cd /root/upc/swapfill
if [ "$SF_UPC" = 1 ]; then
	cc -O2 -DUPC_UVMEXP -DUPC_OBS -I$X/include -o vmlog vmlog.c > /tmp/cc.vmlog 2>&1
else
	# the guest's /usr/include is not the stock kernel's: use the kernel
	# tree's uvmexp.h when the runner staged one
	I=; [ -d $X/include ] && I=-I$X/include
	cc -O2 $I -o vmlog vmlog.c > /tmp/cc.vmlog 2>&1
fi
r=$?; sed 's/^/  cc: /' /tmp/cc.vmlog
[ $r = 0 ] || { fail "cc vmlog rc=$r"; finish; exit 1; }
./vmlog 1 > /tmp/vmlog.probe 2>&1 & p=$!; sleep 2; kill $p 2>/dev/null; wait $p 2>/dev/null
if grep -q 'vmlog:' /tmp/vmlog.probe; then
	sed 's/^/  /' /tmp/vmlog.probe; fail "vmlog does not match the running kernel"; finish; exit 1
fi
say "vmlog ok: $(head -1 /tmp/vmlog.probe | tr ',' '\n' | wc -l | tr -d ' ') columns"
cd /
# The knobs are vm.vnodemin / vm.vtextmin / vm.anonmin (MIB names; the
# kernel stores them in uvmexp.*minpct, in percent).
SF_SYSCTL=$(echo "$SF_SYSCTL" | sed 's/minpct=/min=/g')
if [ -n "$SF_SYSCTL" ]; then
	say "sysctl before: $(sysctl vm.vnodemin vm.vtextmin vm.anonmin 2>&1 | tr '\n' ' ')"
	sysctl $SF_SYSCTL | sed 's/^/  /'
fi
say "sysctl: $(sysctl vm.vnodemin vm.vtextmin vm.anonmin 2>&1 | tr '\n' ' ')"
for d in $(swapctl -l | awk 'NR>1 && $1 ~ /^\/dev/ {print $1}'); do swapctl -d $d; done
swapctl -a /dev/sd0b && say "swap on /dev/sd0b" || fail "swapctl -a /dev/sd0b"
swapctl -lk | sed 's/^/  /'
mkfs1; mnt
/root/upc/swapfill/vmlog 1 > /tmp/vmlog.csv 2>&1 & vp=$!
sleep 1
memhog -H -t $PR_T > /tmp/hog.out 2>&1 &
hp=$!
t0=$(date +%s)
say "memhog -H pid $hp started (t0=$t0), vmlog pid $vp"
(
	echo "epoch,rss_kb,swap_used_kb,swap_total_kb"
	while :; do
		now=$(date +%s)
		rss=$(ps -o rss= -p $hp 2>/dev/null | tr -d ' ')
		set -- $(swapctl -lk | awk 'NR>1 {u+=$3; t+=$2} END {print u+0, t+0}')
		echo "$now,${rss:-},$1,$2"
		if [ -z "$rss" ]; then echo "# memhog ended at $now (+$((now - t0)) s)"; break; fi
		if [ $(( $1 * 100 )) -ge $(( $2 * 99 )) ]; then
			echo "# swap 99% full at $now (+$((now - t0)) s)"; break
		fi
		sleep 1
	done
	kill $vp 2>/dev/null
) > /tmp/rss.csv 2>&1 &
rp=$!
run memhog-W memhog -W -t $PR_T -j $PR_J -z $PR_Z $M
wait $rp 2>/dev/null
kill $hp $vp 2>/dev/null; wait $hp 2>/dev/null
say "hog: $(tail -1 /tmp/hog.out)"
say "$(grep '^#' /tmp/rss.csv)"
dmesg | grep -iE "killed" | tail -5 | sed 's/^/  /'
sed 's/^/VMLOG /' /tmp/vmlog.csv
sed 's/^/RSS /' /tmp/rss.csv
umnt
finish
