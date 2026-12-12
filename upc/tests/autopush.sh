#!/bin/sh
# Commit and push upc/logs (and FINDINGS.md) whenever a summary changes.
W=/home/claude/upc-kasan
cd $W
last=
while :; do
	cur=$(cat upc/logs/gates-summary.txt upc/logs/summary-*.txt upc/FINDINGS.md 2>/dev/null | cksum)
	if [ "$cur" != "$last" ]; then
		git add upc/logs upc/FINDINGS.md upc/tests 2>/dev/null
		if ! git diff --cached --quiet; then
			msg=$(tail -1 upc/logs/summary-A.txt 2>/dev/null || tail -1 upc/logs/gates-summary.txt)
			git commit -q -m "upc: results: $(tail -1 upc/logs/gates-summary.txt | cut -c1-60) / $(echo "$msg" | cut -c1-60)

Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>
Claude-Session: https://claude.ai/code/session_012k5AahTWDfbJqGdjzSM9nz" &&
			git push -q --no-thin home-kasan-triage claude/upc-kasan-tests &&
			ssh home 'cd ~/s/kasan-triage/.work/src && git push -q blackgnezdo claude/upc-kasan-tests' &&
			echo "pushed $(git rev-parse --short HEAD)"
		fi
		last=$cur
	fi
	sleep 120
done
