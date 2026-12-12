#!/bin/sh
# Test O3 fix2 (fix2.diff of 84a5998a8, patch -p1) on the AF tree (first
# O3 fix reverted): tree ef85642cef4, kernel AO2 = KASAN_SYZKALLER.
# Pressure runs sample ps/kills every 5 s (PR_PS) and break into ddb, then
# continue, if no hb/ps line arrives for 30 s (--stall-ddb 30).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3fix2.txt
C=ef85642cef4ad2d436c0c123a915599aafca7bc7
cd $T
echo "$(date +%T) tree $C = 63e8b8ae9be (AF) + fix2.diff (84a5998a8); first O3 fix reverted" >> $S
(cd ~/kasan-triage && bin/kasan negtest $C) > $L/O3fix2-negtest.txt 2>&1
echo "$(date +%T) negtest: rc=$? $(grep -E 'summary:|STATUS:' $L/O3fix2-negtest.txt | tr '\n' ' ')" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'killed: out of swap|UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: no)|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | sort | uniq -c | tr -s ' ' | tr '\n' ' ' | cut -c1-260)" >> $S; }
P="--env PR_PS=1 --stall-ddb 30 --timeout 2400"
r O3fix2-pressure-768M AO2 pressure --mem 768M --env PR_Z=96 $P
r O3fix2-pressure-2G AO2 pressure $P
r O3fix2-swap-768M AO2 pressure --mem 768M --env PR_Z=96 --env PR_SWAP=1 $P
r O3fix2-swap-2G AO2 pressure --env PR_SWAP=1 $P
r O3fix2-fsxmatrix AO2 fsxmatrix --disk 4096 --timeout 10800
echo "$(date +%T) O3fix2 DONE" >> $S
