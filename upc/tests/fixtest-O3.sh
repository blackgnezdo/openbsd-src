#!/bin/sh
# Test the proposed O3 fix (fix.diff of 4a13c4cfd, applied with patch -p1)
# on the AF tree: tree ea520be89c3, kernel AO = KASAN_SYZKALLER
# (KASAN + WITNESS + option UPC, U2-U5 fixes + O3 fix).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3fix.txt
C=ea520be89c33c92ea52451786026453aeb7c79b9
cd $T
echo "$(date +%T) tree $C = 63e8b8ae9be (AF) + O3 fix.diff (4a13c4cfd)" >> $S
(cd ~/kasan-triage && bin/kasan negtest $C) > $L/O3fix-negtest.txt 2>&1
echo "$(date +%T) negtest: rc=$? $(grep -E 'summary:|STATUS:' $L/O3fix-negtest.txt | tr '\n' ' ')" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'killed: [^"]*|UPCRUN HANG|hog: MEMHOG [0-9]+|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | sort -u | head -4 | tr '\n' ' ' | cut -c1-200)" >> $S; }
r O3fix-pressure-768M AO pressure --mem 768M --env PR_Z=96 --timeout 2400
r O3fix-pressure-2G AO pressure --timeout 2400
r O3fix-swap-768M AO pressure --mem 768M --env PR_Z=96 --env PR_SWAP=1 --timeout 2400
r O3fix-swap-2G AO pressure --env PR_SWAP=1 --timeout 2400
r O3ctl-swap-2G-C C pressure --env PR_SWAP=1 --timeout 2400
r O3fix-fsxmatrix AO fsxmatrix --disk 4096 --timeout 10800
r O3fix-stress AO stress --timeout 7200
echo "$(date +%T) O3fix DONE" >> $S
