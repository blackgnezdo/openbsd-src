#!/bin/sh
# Swap-fill observability runs (non-KASAN): GU = GENERIC.MP + option UPC of
# 29aec6ccea6 (AO3 4fd755395e2 + feec09305 counters), GS = GENERIC.MP stock
# 2c399693451.  CSVs and RSS logs go to logs/swapfill/.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
D=$L/swapfill
S=$L/summary-swapfill.txt
mkdir -p $D
cd $T
r() { name=$1; shift; log=$L/SF-$name.log
	./upcrun.py "$@" $log > $L/SF-$name.txt 2>&1
	tr -d '\r' < $log | sed -n 's/^VMLOG //p' > $D/vmlog-$name.csv
	tr -d '\r' < $log | sed -n 's/^RSS //p' > $D/rss-$name.csv
	echo "$(date +%T) SF-$name: $(tail -1 $L/SF-$name.txt) | $(tr -d '\r' < $log | grep -aE 'swap 99% full|memhog ended|FAIL|vmstat -s shows|vmlog ok|UVM: pid' | sed 's/^UPC [0-9:]* //' | sort -u | tr '\n' ';' | cut -c1-300) csv=$(wc -l < $D/vmlog-$name.csv) rss=$(wc -l < $D/rss-$name.csv)" >> $S; }
r GU-1 GU swapfill --env SF_UPC=1 --timeout 1800
r GS-1 GS swapfill --timeout 1800
r GU-minpct0 GU swapfill --env SF_UPC=1 --env "SF_SYSCTL=vm.vnodeminpct=0 vm.vtextminpct=0" --timeout 1800
echo "$(date +%T) SWAPFILL DONE" >> $S
