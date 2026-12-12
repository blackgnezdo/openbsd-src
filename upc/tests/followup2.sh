#!/bin/sh
# partialprobe on C, B, A after the first follow-up.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
until grep -q '^FOLLOWUP-DONE' $S 2>/dev/null; do sleep 60; done
cd $T
for k in C B A; do
	./upcrun.py $k probe $L/probe-$k.log --timeout 1200 > $L/probe-$k.txt 2>&1
	echo "$(date +%T) probe-$k: $(tail -1 $L/probe-$k.txt)" >> $S
done
echo FOLLOWUP2-DONE >> $S
