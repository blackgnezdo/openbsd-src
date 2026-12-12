#!/bin/sh
# After the U2 repro: gate the fixed A (461611bfc04), make it A and AW, rerun the batch.
L=/home/claude/upc-kasan/upc/logs
G=$L/gates-summary.txt
A=461611bfc044343009752f72839875811996b569
until grep -q DONE $L/summary-U2.txt 2>/dev/null; do sleep 20; done
cd ~/kasan-triage
bin/kasan negtest $A > $L/negtest-A3.txt 2>&1; echo "negtest A3 (U2 fix) rc=$?" >> $G
bin/kasan cycle $A > $L/cycle-A3-witness.txt 2>&1; r=$?; echo "cycle A3 (U2 fix) rc=$r" >> $G
ssh home "cp -p ~/s/kasan-triage/.work/build/KASAN_SYZKALLER/bsd ~/s/kasan-triage/.work/build/KASAN_SYZKALLER/bsd.gdb ~/upck/kern/AW/ && echo $A KASAN_SYZKALLER > ~/upck/kern/AW/COMMIT && rm -rf ~/upck/kern/A && cp -Rp ~/upck/kern/A1 ~/upck/kern/A"
[ $r = 0 ] || { echo "STOP: cycle A3 not clean" >> $G; exit 1; }
mv $L/summary-A.txt $L/summary-A.run1-U2.txt
/home/claude/upc-kasan/upc/tests/batch-A.sh
