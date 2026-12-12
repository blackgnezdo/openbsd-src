#!/bin/sh
# upcenable=0 controls for U3 (nfssilly): AF x3, unfixed A x2 more
# (U3-A-mode0-real is the first A run).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-U345fix.txt
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'upcenable: [0-9] -> [0-9]|vref used[^"]*|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | head -3 | tr '\n' ' ' | cut -c1-160)" >> $S; }
for i in 1 2 3; do r U3fix-silly-m0-$i AF nfssilly --env NFS_MODE=0 --timeout 900; done
for i in 2 3; do r U3-A-mode0-real-$i A nfssilly --env NFS_MODE=0 --timeout 900; done
echo "$(date +%T) CTL-MODE0 DONE" >> $S
