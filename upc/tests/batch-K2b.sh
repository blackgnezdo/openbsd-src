#!/bin/sh
# K2b: hypothesis checks after K2.
#   hdr-AH2, hdr-AH1e: suites/h2hdr.sh, a stale volume header after
#     newfs -s over a grown fs (K2 growfs v2 control: testcheck + EDOM).
#   bulkfree10: K2's bulkfree step never ran a bulkfree (lib.sh's
#     H2_BULKFREE=60 beat the suite's 20, the disk filled first); rerun at 10 s.
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-K2.txt
G='--guest $HOME/upck/guest-h2.raw'
H="--env UPC_FS=hammer2 --no-fsck"
W="--env WITNESS_WATCH=2 --lor-ok"
cd $T
r() { log=$1; shift; ./upcrun.py $G "$@" $L/$log.log > $L/$log.txt 2>&1
	echo "$(date +%T) $log: $(tail -1 $L/$log.txt) fails=$(grep -ac 'UPC [0-9:]* FAIL' $L/$log.log) bulkfree_ok=$(grep -ac 'h2 bulkfree rc=0' $L/$log.log) bulkfree_busy=$(grep -ac 'h2 bulkfree rc=1 ioctl: Device busy' $L/$log.log) $(tr -d '\r' < $L/$log.log | grep -aoE 'UPC [0-9:]+ (PASS [a-z]+ mount|[a-z]+ mount failed: [^"]{0,60}|mount failures: [a-z ]*|bulkfree passes completed[^"]{0,30})|FAIL [^"]{0,60}|panic: [^"]*|KASAN: [^"]{0,80}|hammer2_chain_testcheck|END rc=[a-z0-9]+' | sed 's/^UPC [0-9:]* //' | sort -u | tr '\n' ';' | cut -c1-500)" >> $S; }
steps=${*:-hdr-AH2 hdr-AH1e bulkfree10}
echo "$(date +%T) K2b start: $steps" >> $S
for s in $steps; do case $s in
hdr-*)	k=${s#hdr-}; r K2b-$k-hdr $k h2hdr $H $W --disk 4096 --timeout 1200 ;;
bulkfree10) r K2b-AH2-bulkfree10 AH2 h2bulkfree $H $W --disk 4096 --env H2_BULKFREE=10 --timeout 3600 ;;
bulkfree16g) r K2b-AH2-bulkfree16g AH2 h2bulkfree $H $W --disk 16384 --env H2_BULKFREE=10 --timeout 3600 ;;
*)	echo "unknown step $s" >> $S ;;
esac; done
echo "$(date +%T) K2b DONE $steps" >> $S
