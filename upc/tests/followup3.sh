#!/bin/sh
# Crash test again with the journal on /root (rc clears /tmp = /var/tmp).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
until grep -q '^FOLLOWUP2-DONE' $S 2>/dev/null; do sleep 60; done
cd $T
for i in 1 2 3; do
	./upcrun.py A crashrun $L/A-crash2-$i.log --phase2 crashverify --kill-on "FSYNCLAT CHECKPOINT $((4 + 4 * i)) " --env SEED=$i --timeout 3600 > $L/A-crash2-$i.txt 2>&1
	echo "$(date +%T) A-crash2-$i: $(tail -1 $L/A-crash2-$i.txt)" >> $S
done
echo FOLLOWUP3-DONE >> $S
