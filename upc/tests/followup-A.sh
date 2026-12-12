#!/bin/sh
# Runs after batch-A finishes: the cells/suites that needed harness fixes.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
until grep -q '^DONE' $S 2>/dev/null; do sleep 60; done
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S; }
r A-fsx-reopen A fsxmatrix --env FSX_CELLS=reopen --disk 4096 --timeout 3600
echo FOLLOWUP-DONE >> $S
