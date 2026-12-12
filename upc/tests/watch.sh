#!/bin/sh
# Emit verdict lines from summaries and FAIL/panic/END lines from the newest
# live console log, switching as runs change.
cd /home/claude/upc-kasan/upc/logs
touch summary-A.txt summary-U2.txt summary-U2fix.txt summary-U3.txt
tail -n 0 -F summary-A.txt summary-U2.txt summary-U2fix.txt summary-U3.txt gates-summary.txt 2>/dev/null | grep --line-buffered -vE "^==>|^$" &
cur=; tp=
while :; do
	n=$(ls -t *.log.live 2>/dev/null | head -1)
	if [ -n "$n" ] && [ "$n" != "$cur" ]; then
		[ -n "$tp" ] && kill $tp 2>/dev/null
		cur=$n
		echo "watching $n"
		tail -n +1 -F "$n" 2>/dev/null | grep --line-buffered -aE "UPC .*(FAIL|END rc|BEGIN)|panic:|KASAN: invalid|Stopped at|witness:|lock order|uvm_fault\(" &
		tp=$!
	fi
	sleep 10
done
