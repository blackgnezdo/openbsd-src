#!/bin/sh
# Test the proposed U2 fix 5510e2f3c (tree 53e83b2c79f, kernel AP =
# KASAN_SYZKALLER: KASAN + WITNESS + option UPC): negtest gate, U2 repro x3,
# UPC regress, stress cells.  Then resume the rest of batch A.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-U2fix.txt
C=53e83b2c79fca212df8933500023372f561541a3
cd $T
echo "$(date +%T) tree $C = 902d0bc8e56 + 5510e2f3c + option UPC (6c714fd4503 not in tree)" >> $S
(cd ~/kasan-triage && bin/kasan negtest $C) > $L/U2fix-negtest.txt 2>&1
echo "$(date +%T) negtest: rc=$? $(grep -E 'summary:' $L/U2fix-negtest.txt)" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -ao 'Flags: 0x[0-9a-f]*\|panic: [^"]*\|KASAN: invalid[^"]*' $L/$log.log | head -2 | tr '\n' ' ' | cut -c1-120)" >> $S; }
for i in 1 2 3; do r U2fix-repro-$i AP fsxmatrix --env FSX_FS=ffs16k --env FSX_CELLS=flush --timeout 1800; done
r U2fix-regress AP regress --env "REGRESS_DIRS=sys/uvm/upc" --timeout 3600
r U2fix-stress AP stress --timeout 7200
r U2fix-fsxmatrix AP fsxmatrix --disk 4096 --timeout 10800
echo "$(date +%T) U2fix DONE" >> $S
# resume batch A from where it was stopped
L2=$L/summary-A.txt
rr() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt)" >> $L2; }
rr A-pressure-768M A pressure --mem 768M --env PR_Z=96 --timeout 3600
rr A-pressure-2G A pressure --timeout 3600
rr A-nfs A nfs --timeout 7200
rr AW-stress AW stress --timeout 7200
ssh home 'mkdir -p ~/e2fstest/kern/upc-A && cp -p ~/upck/kern/A/bsd ~/upck/kern/A/bsd.gdb ~/e2fstest/kern/upc-A/'
(cd /home/claude/e2fstest && python3 e2run.py --cpus 4 --size 4096 --env FSX_N=20000 --env FSS_N=5000 upc-A fsx $L/A-e2fstest-fsx.log > $L/A-e2fstest-fsx.txt 2>&1); echo "$(date +%T) A-e2fstest-fsx: $(tail -1 $L/A-e2fstest-fsx.txt)" >> $L2
echo DONE >> $L2
