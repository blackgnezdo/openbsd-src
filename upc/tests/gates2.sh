#!/bin/sh
# Second gate round after the transfer-image fix and the UPC negtest cases.
L=/home/claude/upc-kasan/upc/logs
G=$L/gates-summary.txt
cd ~/kasan-triage
NOFIX=bcb6d39042b6e9edc4eb78921bb19b2a6285c461
A=cefd63df567f408b91278c9643f3aaed650b71e3
B=902d0bc8e5620253cca9732866993db9de66b9f6
bin/kasan negtest $NOFIX > $L/negtest-A-nofix.txt 2>&1; echo "negtest A-nofix rc=$? (expect 3: upc_image_clean false positive)" >> $G
bin/kasan negtest $A > $L/negtest-A2.txt 2>&1; echo "negtest A2 rc=$?" >> $G
bin/kasan negtest $B > $L/negtest-B2.txt 2>&1; echo "negtest B2 rc=$?" >> $G
bin/kasan cycle $A > $L/cycle-A2-witness.txt 2>&1; r=$?; echo "cycle A2 rc=$r" >> $G
ssh home "mkdir -p ~/upck/kern/AW && cp -p ~/s/kasan-triage/.work/build/KASAN_SYZKALLER/bsd ~/s/kasan-triage/.work/build/KASAN_SYZKALLER/bsd.gdb ~/upck/kern/AW/ && echo $A KASAN_SYZKALLER > ~/upck/kern/AW/COMMIT"
while ssh home 'pgrep -f buildk.sh' >/dev/null; do sleep 30; done
ssh home "~/upck/bin/buildk.sh A $A && ~/upck/bin/buildk.sh B $B" >> $L/buildk.txt 2>&1; echo "rebuilt A B rc=$?" >> $G
[ $r = 0 ] || { echo "STOP: cycle A2 not clean" >> $G; exit 1; }
/home/claude/upc-kasan/upc/tests/batch-A.sh
