# uvm_pc_backing churn: HAMMER2 keeps every device block in a backing
# group.  With dio_limit at its floor (16) and an anonymous hog holding
# most of RAM, idle groups are reclaimed and re-read constantly while
# fsstress creates/renames/removes many small files and readers walk the
# tree cold.  Then remount, fsck_hammer2, full read-back.
. /root/upc/lib.sh
UPC_FS=hammer2; . $T/fs-hammer2.sh
: ${CH_T:=900} ${CH_P:=8} ${CH_N:=20000} ${SEED:=1} ${H2_DIOLIMIT:=16}
say "BEGIN h2churn t=$CH_T p=$CH_P n=$CH_N dio_limit=$H2_DIOLIMIT hog=${CH_HOG:-on}"
info
buildprogs
for d in $(swapctl -l | awk 'NR>1 && $1 ~ /^\/dev/ {print $1}'); do swapctl -d $d && say "swap off $d"; done
mkfs1; mnt
if [ "${CH_HOG:-on}" = on ]; then
	memhog -H ${CH_M:+-m $CH_M} -t $CH_T > /tmp/hog.out 2>&1 &
	hp=$!
fi
( while :; do say "hb $(vmstat | tail -1)"; sleep 30; done ) &
hb=$!
mkdir -p $M/fss
( i=0; end=$(( $(date +%s) + CH_T )); while [ $(date +%s) -lt $end ]; do
	$T/fsstress -d $M/fss -p $CH_P -n $CH_N -s $((SEED + i)) > /tmp/fss.$i.out 2>&1 || { echo "FAIL fsstress pass $i"; tail -20 /tmp/fss.$i.out; }
	echo "INFO fsstress pass $i done"; i=$((i + 1))
done ) > /tmp/fssloop.out 2>&1 &
fp=$!
# cold readers: walk and read everything, repeatedly
( end=$(( $(date +%s) + CH_T )); while [ $(date +%s) -lt $end ]; do
	find $M -type f -exec cat {} + > /dev/null 2>&1; sleep 1
done ) &
rp=$!
wait $fp
kill $rp $hb ${hp:-} 2>/dev/null; wait ${hp:-} 2>/dev/null
grep -E '^(FAIL|INFO)' /tmp/fssloop.out | tail -40 | sed 's/^/  /'
grep -q '^FAIL' /tmp/fssloop.out && fail "fsstress (see above)"
[ -n "${hp:-}" ] && say "hog: $(tail -1 /tmp/hog.out)"
dmesg | grep -iE "out of memory|killed|uvm_fault|hammer2" | tail -10 | sed 's/^/  /'
remount
n=$(find $M | wc -l)
find $M -type f -exec cat {} + > /dev/null || fail "read-back"
say "read-back $n entries"
umnt
finish
