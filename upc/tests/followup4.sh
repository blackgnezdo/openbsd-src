#!/bin/sh
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
until grep -q '^FOLLOWUP3-DONE' $S 2>/dev/null; do sleep 60; done
cd $T
for k in C B A; do
	./upcrun.py $k wbumount $L/wbumount-$k.log --timeout 1200 > $L/wbumount-$k.txt 2>&1
	echo "$(date +%T) wbumount-$k: $(tail -1 $L/wbumount-$k.txt)" >> $S
done
echo FOLLOWUP4-DONE >> $S
