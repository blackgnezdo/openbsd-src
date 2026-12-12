#!/bin/sh
# O3 at 2G: attribute A's stall on B and C, and capture ddb ps/trace on A.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3.txt
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -ao 'panic: [^"]*' $L/$log.log | head -1 | cut -c1-80)" >> $S; }
r B-pressure-2G B pressure --timeout 2400
r C-pressure-2G C pressure --timeout 2400
r A-pressure-2G-h A pressure --timeout 2400
echo QUEUE3-DONE >> $S
