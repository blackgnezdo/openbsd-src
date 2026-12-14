#!/bin/sh
# Swap-fill round 3 (non-KASAN): vm.filemax on GU = 29aec6ccea6 + a86b61303
# + 2bb417f99 (ba78f7309e6).  a: default load, b: hog only 120 s.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
D=$L/swapfill
S=$L/summary-swapfill3.txt
cd $T
r() { name=$1; shift; log=$L/SF3-$name.log
	./upcrun.py "$@" $log > $L/SF3-$name.txt 2>&1
	tr -d '\r' < $log | sed -n 's/^VMLOG //p' > $D/vmlog3-$name.csv
	tr -d '\r' < $log | sed -n 's/^RSS //p' > $D/rss3-$name.csv
	echo "$(date +%T) SF3-$name: $(tail -1 $L/SF3-$name.txt) | $(tr -d '\r' < $log | grep -aE 'swap 99% full|memhog ended|FAIL|disks:|filemax check|sysctl:|vmlog ok: [0-9]+|UVM: pid|hog:' | sed 's/^UPC [0-9:]* //; s/columns:.*/columns/' | sort -u | tr '\n' ';' | cut -c1-400) csv=$(wc -l < $D/vmlog3-$name.csv) rss=$(wc -l < $D/rss3-$name.csv)" >> $S; }
U="--env SF_UPC=1"
r GU-fm20-a GU swapfill $U --env SF_FMCHECK=1 --env SF_SYSCTL=vm.filemax=20 --timeout 1800
r GU-fm40-a GU swapfill $U --env SF_SYSCTL=vm.filemax=40 --timeout 1800
r GU-fm20-b GU swapfill $U --env SF_SYSCTL=vm.filemax=20 --env SF_W=0 --env PR_T=120 --timeout 1200
echo "$(date +%T) SWAPFILL3 DONE" >> $S
