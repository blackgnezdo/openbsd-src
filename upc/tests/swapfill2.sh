#!/bin/sh
# Swap-fill round 2 (non-KASAN): vmlog a86b61303 with per-disk counters.
#   a: default load (hog 1828 MB + memhog -W -j 4 -z 192)
#   b: hog only, 120 s
#   c: small writer set, memhog -W -j 4 -z 48
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
D=$L/swapfill
S=$L/summary-swapfill2.txt
cd $T
r() { name=$1; shift; log=$L/SF2-$name.log
	./upcrun.py "$@" $log > $L/SF2-$name.txt 2>&1
	tr -d '\r' < $log | sed -n 's/^VMLOG //p' > $D/vmlog2-$name.csv
	tr -d '\r' < $log | sed -n 's/^RSS //p' > $D/rss2-$name.csv
	echo "$(date +%T) SF2-$name: $(tail -1 $L/SF2-$name.txt) | $(tr -d '\r' < $log | grep -aE 'swap 99% full|memhog ended|FAIL|disks:|vmlog ok: [0-9]+|UVM: pid|hog:' | sed 's/^UPC [0-9:]* //; s/columns:.*/columns/' | sort -u | tr '\n' ';' | cut -c1-400) csv=$(wc -l < $D/vmlog2-$name.csv) rss=$(wc -l < $D/rss2-$name.csv)" >> $S; }
for k in GU GS; do
	u=; [ $k = GU ] && u="--env SF_UPC=1"
	r $k-a $k swapfill $u --timeout 1800
	r $k-b $k swapfill $u --env SF_W=0 --env PR_T=120 --timeout 1200
	r $k-c $k swapfill $u --env PR_Z=48 --timeout 1800
done
echo "$(date +%T) SWAPFILL2 DONE" >> $S
