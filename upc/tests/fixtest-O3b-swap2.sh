#!/bin/sh
# 2G swap-on control that does not exhaust swap: hog -m 1400 (1G swap).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3fix2.txt
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: no)|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-200) maxswap=$(grep -aoE 'swap [0-9]+K used' $L/$log.log | awk '{print $2}' | sort -n | tail -1)" >> $S; }
P="--env PR_PS=1 --env PR_SWAP=1 --env PR_M=1400 --stall-ddb 30 --timeout 2400"
r O3fix2-swap-2G-m1400 AO2 pressure $P
r O3ctl-swap-2G-m1400-C C pressure $P
echo "$(date +%T) O3fix2-swap2 DONE" >> $S
