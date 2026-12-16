#!/bin/sh
# h2prep.sh BASE: commit HAMMER2-complete.diff on top of BASE (the O3e T14
# tree, #1+#4) in the kasan-triage repo as branch h2k1, check it out
# detached at ~/upck/src-h2 for staging, and print the new commit (TH).
set -e
base=${1:?usage: h2prep.sh BASE}
D=$(cd $(dirname $0)/../hammer2 && pwd)
R=$HOME/s/kasan-triage/.work/src
S=$HOME/upck/src-h2
cd $R
git diff --quiet && git diff --cached --quiet || { echo "dirty tree in $R"; exit 1; }
git checkout -q -b h2k1 $base
patch -p0 --dry-run -s < $D/HAMMER2-complete.diff
patch -p0 -s < $D/HAMMER2-complete.diff
git add -A sys sbin include distrib
# patch leaves .orig backups of every file it touched, and the tree has an
# untracked sys/kern/sysv_shm.c.orig: keep all of them out of the commit
git diff --cached --name-only | grep -E "\.(orig|rej|patch)$" | while read f; do git rm -q --cached -f "$f"; [ "$f" = sys/kern/sysv_shm.c.orig ] || rm -f "$f"; done
if git diff --cached --name-only | grep -E "\.(orig|rej|patch)$"; then echo "stray files staged"; exit 1; fi
git commit -q -m "HAMMER2-complete.diff on $(git rev-parse --short $base) (UPC + #1+#4)"
th=$(git rev-parse --short=12 HEAD)
git checkout -q -
# a detached worktree, so stage-image.py's git log names the tree
git worktree remove --force $S 2>/dev/null || rm -rf $S
git worktree add -q --detach $S $th
echo "TH=$th (worktree $S)"
