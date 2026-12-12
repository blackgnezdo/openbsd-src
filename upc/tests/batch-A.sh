#!/bin/sh
# Plan sections 2 and 3 on kernel A (and AW), one run at a time.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-A.txt
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $S; }
./stage-image.py > $L/stage-image.txt 2>&1; echo "stage-image: $(tail -1 $L/stage-image.txt)" >> $S
r A-setup A setup --timeout 7200
r A-regress A regress --timeout 7200
r A-fsxmatrix A fsxmatrix --disk 4096 --timeout 10800
r A-stress A stress --timeout 5400
r A-crash A crashrun --phase2 crashverify --kill-on 'FSYNCLAT CHECKPOINT 8 ' --timeout 3600
r A-wberr A wberr --timeout 3600
r A-pressure-768M A pressure --mem 768M --env PR_Z=96 --timeout 3600
r A-pressure-2G A pressure --timeout 3600
r A-nfs A nfs --timeout 7200
r AW-stress AW stress --timeout 7200
ssh home 'mkdir -p ~/e2fstest/kern/upc-A && cp -p ~/upck/kern/A/bsd ~/upck/kern/A/bsd.gdb ~/e2fstest/kern/upc-A/'
(cd /home/claude/e2fstest && python3 e2run.py --cpus 4 --size 4096 --env FSX_N=20000 --env FSS_N=5000 upc-A fsx $L/A-e2fstest-fsx.log > $L/A-e2fstest-fsx.txt 2>&1); echo "$(date +%T) A-e2fstest-fsx: $(tail -1 $L/A-e2fstest-fsx.txt)" >> $S
echo DONE >> $S
