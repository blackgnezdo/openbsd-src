#!/bin/sh
# U2 reproduction: fsx 'flush' cell on FFS 16k, 3x on unfixed A0, 3x on
# fixed A1, once on B (no option UPC).
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-U2.txt
cd $T
ssh home '~/upck/bin/buildk.sh A1 461611bfc044343009752f72839875811996b569' >> $L/buildk.txt 2>&1 || { echo "build A1 failed" >> $S; exit 1; }
for k in A0 A0 A0 A1 A1 A1 B; do
	i=$((${i:-0} + 1))
	./upcrun.py $k fsxmatrix $L/U2-$i-$k.log --env FSX_FS=ffs16k --env FSX_CELLS=flush --timeout 1800 > $L/U2-$i-$k.txt 2>&1
	echo "$(date +%T) U2 run $i $k: $(tail -1 $L/U2-$i-$k.txt) $(grep -ao 'panic: [^"]*' $L/U2-$i-$k.log | head -1 | cut -c1-80)" >> $S
done
echo DONE >> $S
