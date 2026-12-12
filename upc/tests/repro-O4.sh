#!/bin/sh
T=/home/claude/upc-kasan/upc/tests
L=/home/claude/upc-kasan/upc/logs
S=$L/summary-U3.txt
cd $T
./upcrun.py A nfsrw $L/O4-A-warmread.log --timeout 900 > $L/O4-A-warmread.txt 2>&1
echo "$(date +%T) O4-A-warmread: $(tail -1 $L/O4-A-warmread.txt)" >> $S
