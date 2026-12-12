#!/bin/sh
# One ordered queue after batch A (replaces followup-A/2/3/4.sh).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
until grep -q '^DONE' $S 2>/dev/null; do sleep 60; done
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S; }
./repro-U3.sh
r B-nfs B nfs --timeout 7200
r C-nfs C nfs --env NFS_MODES=0 --timeout 7200
# pressure hang (768M, no swap): capture ddb on A, then attribute on B and C
r A-pressure-768M-h A pressure --mem 768M --env PR_Z=96 --timeout 1800
r B-pressure-768M B pressure --mem 768M --env PR_Z=96 --timeout 1800
r C-pressure-768M C pressure --mem 768M --env PR_Z=96 --timeout 1800
r A-fsx-reopen A fsxmatrix --env FSX_CELLS=reopen --disk 4096 --timeout 3600
for k in C B A; do r probe-$k $k probe --timeout 1200; done
for i in 1 2 3; do r A-crash2-$i A crashrun --phase2 crashverify --kill-on "FSYNCLAT CHECKPOINT $((4 + 4 * i)) " --env SEED=$i --timeout 3600; done
for k in C B A; do r wbumount-$k $k wbumount --timeout 1200; done
echo QUEUE-DONE >> $S
