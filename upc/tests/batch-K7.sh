#!/bin/sh
# K7: the HAMMER2 witness LOR h2ip -> h2vn_lk (fsstress, every fsx run).
#   AH7d = AH4 tree + k7-witness-stack-diag.diff (prints the reversing stack)
#   AH7  = AH7d + k7-h2-vinit-alias.diff (checkalias without the inode lock)
# RUNBOOK-K7.md.  Usage: batch-K7.sh [STEP...]; steps: diag fix fsx2big
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K7.txt
G='--guest $HOME/upck/guest-h2.raw'
H="--env UPC_FS=hammer2 --no-fsck"
W="--env WITNESS_WATCH=2"	# no --lor-ok: a LOR fails the run
F="--env FSX_FS=h2 --env FSX_CELLS=nommap --disk 4096 --timeout 3600"
cd $T
r() { log=$1; shift; ./upcrun.py $G "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) passes=$(grep -ac 'UPC [0-9:]* PASS' $L/$log.log) lor=$(grep -ac 'lock order reversal' $L/$log.log) $(tr -d '\r' < $L/$log.log | grep -aA40 'lock order reversal' | grep -aoE '^ (1st|2nd|3rd) [^ ]+ [^ ]+|#[0-9]+ +[a-z_0-9]+' | head -40 | tr '\n' ' ' | cut -c1-600) $(grep -aoE 'panic: [^"]*|KASAN: [^"]{0,80}|UPCRUN HANG|FAIL [^"]{0,60}|END rc=[a-z0-9]+' $L/$log.log | sort -u | tr '\n' ' ' | cut -c1-200)" >> $S; }
steps=${*:-diag fix fsx2big}
echo "$(date +%T) K7 start: $steps; AH7d $(ssh -o BatchMode=yes home cat upck/kern/AH7d/COMMIT) AH7 $(ssh -o BatchMode=yes home cat upck/kern/AH7/COMMIT)" >> $S
for s in $steps; do case $s in
diag)	r K7-AH7d-fsx AH7d fsxmatrix $H $W $F ;;
fix)	for n in 1 2 3; do r K7-AH7-fsx-$n AH7 fsxmatrix $H $W $F; done ;;
fsx2big) r K7-AH7-fsx2big AH7 fsxmatrix $H $W --disk 16384 --env "FSX_FS=h2 h2c" --env FSX_CELLS=big --env H2_BULKFREE=30 --timeout 3600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K7 DONE $steps" >> $S
