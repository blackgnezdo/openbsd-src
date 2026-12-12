#!/bin/sh
# After fixtest-O3b.sh: memhog was killed in O3fix2-swap-2G. Rerun the 2G
# swap-on control with swap usage sampled every 5 s: AO2 x2, C x1.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-O3fix2.txt
until grep -q 'O3fix2 DONE' $S; do sleep 30; done
cd $T
r() { log=$1; shift; ./upcrun.py "$@" $L/$log.log > $L/$log.txt 2>&1; echo "$(date +%T) $log: $(tail -1 $L/$log.txt) $(grep -aoE 'UVM: pid [0-9]+ \([a-z]+\)|UPCRUN (HANG|STALL [0-9]+: no)|hog: [A-Za-z ]*[0-9]+ MB|hog: MEMHOG [0-9]+|OK memhog W [0-9]+|panic: [^"]*|KASAN: invalid[^"]*|witness: [^"]*' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-200) maxswap=$(grep -aoE 'swap [0-9]+K used' $L/$log.log | awk '{print $2}' | sort -n | tail -1)" >> $S; }
P="--env PR_PS=1 --env PR_SWAP=1 --stall-ddb 30 --timeout 2400"
r O3fix2-swap-2G-r2 AO2 pressure $P
r O3fix2-swap-2G-r3 AO2 pressure $P
r O3ctl-swap-2G-C-r2 C pressure $P
echo "$(date +%T) O3fix2-swap DONE" >> $S
