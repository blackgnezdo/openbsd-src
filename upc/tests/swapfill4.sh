#!/bin/sh
# Swap-fill round 4 (non-KASAN): hog-work normalisation (memhog HOGPAGES).
# GU = ba78f7309e6 with vm.filemax=0, GS = stock.  b: hog only 120 s,
# c: hog + memhog -W -j 4 -z 48.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
D=$L/swapfill
S=$L/summary-swapfill4.txt
cd $T
r() { name=$1; shift; log=$L/SF4-$name.log
	./upcrun.py "$@" $log > $L/SF4-$name.txt 2>&1
	tr -d '\r' < $log | sed -n 's/^VMLOG //p' > $D/vmlog4-$name.csv
	tr -d '\r' < $log | sed -n 's/^RSS //p' > $D/rss4-$name.csv
	tr -d '\r' < $log | sed -n 's/^HOGP //p' > $D/hogpages4-$name.txt
	echo "$(date +%T) SF4-$name: $(tail -1 $L/SF4-$name.txt) | $(tr -d '\r' < $log | grep -aE 'swap 99% full|memhog ended|FAIL|disks:|filemax check|sysctl:|vmlog ok: [0-9]+|UVM: pid|hog:' | sed 's/^UPC [0-9:]* //; s/columns:.*/columns/' | sort -u | tr '\n' ';' | cut -c1-400) csv=$(wc -l < $D/vmlog4-$name.csv) hogp=$(wc -l < $D/hogpages4-$name.txt) rss=$(wc -l < $D/rss4-$name.csv)" >> $S; }
U="--env SF_UPC=1"
r GU-b GU swapfill $U --env SF_FMCHECK=1 --env SF_W=0 --env PR_T=120 --timeout 1200
r GU-c GU swapfill $U --env PR_Z=48 --timeout 1800
r GS-b GS swapfill --env SF_W=0 --env PR_T=120 --timeout 1200
r GS-c GS swapfill --env PR_Z=48 --timeout 1800
echo "$(date +%T) SWAPFILL4 DONE" >> $S
