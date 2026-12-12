# Plan item 3g: no swap, dirty-heavy writers on sd1a plus an anonymous hog.
. /root/upc/lib.sh
: ${PR_T:=600} ${PR_J:=4} ${PR_Z:=192}
say "BEGIN pressure t=$PR_T j=$PR_J z=${PR_Z}M"
info
buildprogs
swapctl -l | sed 's/^/  /'
for d in $(swapctl -l | awk 'NR>1 && $1 ~ /^\/dev/ {print $1}'); do swapctl -d $d && say "swap off $d"; done
mkfs1; mnt
vmstat -s > /tmp/vmstat.before
memhog -H -t $PR_T > /tmp/hog.out 2>&1 &
hp=$!
( while :; do say "hb $(vmstat | tail -1)"; sleep 30; done ) &
hb=$!
run memhog-W memhog -W -t $PR_T -j $PR_J -z $PR_Z $M
kill $hp $hb 2>/dev/null; wait $hp; say "hog: $(tail -1 /tmp/hog.out)"
dmesg | grep -iE "out of memory|killed|oom|uvm_fault" | tail -5 | sed 's/^/  /'
vmstat -s > /tmp/vmstat.after
diff /tmp/vmstat.before /tmp/vmstat.after | grep -iE "file|dirty|writeback|free" | sed 's/^/  vmstat /'
remount
umnt
finish
