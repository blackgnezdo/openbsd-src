#!/bin/sh
# O3 fix3 (fix3-over-fix2.diff of 6e38c8c67 on the AO2 tree): tree
# 4fd755395e2, kernel AO3.  Experiment: AO2 + experiment-nobias.diff
# (refault bias forced to 0, not a fix): tree e6c8e5c4cb6, kernel AON.
# Swap-on runs log swap use and uvmx (refault bias, file refaults and
# evictions, read with the tree's struct uvmexp) every 5 s.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3fix3.txt
C=4fd755395e28fdf040b6787c6b6da2e03231a15b
cd $T
echo "$(date +%T) AO3 tree $C = AO2 ef85642cef4 + fix3-over-fix2.diff (6e38c8c67) (= AF + fix3.diff); AON tree e6c8e5c4cb6 = AO2 + experiment-nobias.diff" >> $S
(cd ~/kasan-triage && bin/kasan negtest $C) > $L/O3fix3-negtest.txt 2>&1
echo "$(date +%T) negtest: rc=$? $(grep -E 'summary:|STATUS:' $L/O3fix3-negtest.txt | tr '\n' ' ')" >> $S
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: no)|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*|size mismatch[^"]*' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-220) maxswap=$(grep -aoE 'swap [0-9]+K used' $L/$log.log | awk '{print $2}' | sort -n | tail -1) full99=$(grep -aE '^UPC [0-9:]+ swap ' $L/$log.log | tr -d '\r' | awk '{split($4,a,"K"); split($7,b,"K"); if (a[1] >= b[1]*0.99) {print $2; exit}}')" >> $S; }
P="--env PR_PS=1 --stall-ddb 30 --timeout 2400"
r O3fix3-pressure-768M AO3 pressure --mem 768M --env PR_Z=96 $P
r O3fix3-pressure-2G AO3 pressure $P
for i in 1 2 3; do r O3fix3-swap-2G-$i AO3 pressure --env PR_SWAP=1 $P; done
r O3nobias-swap-2G AON pressure --env PR_SWAP=1 $P
r O3fix3-fsxmatrix AO3 fsxmatrix --disk 4096 --timeout 10800
echo "$(date +%T) O3fix3 DONE" >> $S
