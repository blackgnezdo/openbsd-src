#!/bin/sh
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
D=$L/swapfill
S=$L/summary-swapfill.txt
cd $T
r() { name=$1; shift; log=$L/SF-$name.log
	./upcrun.py "$@" $log > $L/SF-$name.txt 2>&1
	tr -d '\r' < $log | sed -n 's/^VMLOG //p' > $D/vmlog-$name.csv
	tr -d '\r' < $log | sed -n 's/^RSS //p' > $D/rss-$name.csv
	echo "$(date +%T) SF-$name: $(tail -1 $L/SF-$name.txt) | $(tr -d '\r' < $log | grep -aE 'swap 99% full|memhog ended|FAIL|vmlog ok|UVM: pid' | sed 's/^UPC [0-9:]* //' | sort -u | tr '\n' ';' | cut -c1-300) csv=$(wc -l < $D/vmlog-$name.csv) rss=$(wc -l < $D/rss-$name.csv)" >> $S; }
r GS-2 GS swapfill --timeout 1800
echo "$(date +%T) SWAPFILL-GS DONE" >> $S
