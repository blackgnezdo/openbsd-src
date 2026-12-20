#!/bin/sh
# anchors.sh TARGET [OVERRIDE_DIR|-] [OPTS...]
# Are TARGET's must_reach anchors reachable?  Use when a model is too large
# for cbmc.sh's full location coverage (--cover location: 158k+ goals).
#
# Stages every file in TARGET's sources and included (overlaid with
# OVERRIDE_DIR when given) into a scratch directory, instruments each line
# matching a must_reach anchor with __CPROVER_cover(1), builds model.gb via
# CBMC_DRY=1 cbmc.sh, and runs cbmc --cover cover (one goal per anchor, with
# cbmc.sh's --object-bits 12, vsnprintf unwind, timeout, and memory limit).
#
# Run from regress/sys/cbmc (or pass a path to TARGET).
# Output: per-anchor match counts, followed by SATISFIED/FAILED goal lines.
# Exit status: 0 if every anchor matched >=1 line and all goals SATISFIED,
#              1 if an anchor matched 0 lines or any goal FAILED,
#              2 on build/timeout/tool error.

set -eu
t=${1:?usage: anchors.sh TARGET [OVERRIDE_DIR|-] [OPTS...]}
shift
od=""
if [ $# -gt 0 ]; then
	case "$1" in
	-)	shift;;
	-*)	;;
	*)	[ -d "$1" ] || { echo "anchors.sh: no such override dir: $1" >&2; exit 2; }
		od=$(cd "$1" && pwd)
		shift;;
	esac
fi

if [ -d "$t" ]; then
	T=$(cd "$t" && pwd)
else
	top=$(git rev-parse --show-toplevel 2>/dev/null || pwd)
	T=$(cd "$top/regress/sys/cbmc/$t" && pwd)
fi
HERE=$(cd "$T/../.." && pwd)
[ -f "$HERE/cbmc.sh" ] || HERE=$(cd "$(git -C "$T" rev-parse --show-toplevel)/regress/sys/cbmc" && pwd)
SYS=$(cd "$HERE/../../../sys" && pwd)

S=$(mktemp -d)
trap 'rm -rf "${S:?}"' EXIT

# Stage every kernel file the target compiles or includes, then overlay OVERRIDE_DIR.
for list in "$T/sources" "$T/included"; do
	[ -f "$list" ] || continue
	while IFS= read -r rel; do
		[ -n "$rel" ] || continue
		[ -f "$SYS/$rel" ] && cp "$SYS/$rel" "$S/$(basename "$rel")"
	done < "$list"
done
if [ -n "$od" ]; then
	cp "$od"/*.[ch] "$S"/ 2>/dev/null || true
fi

python3 -I - "$S" "$T/must_reach" <<'P'
import os, re, sys
d, mr = sys.argv[1], sys.argv[2]
bad = 0
for a in open(mr).read().splitlines():
    if not a:
        continue
    f, text = a.split(':', 1)
    p = os.path.join(d, f)
    if not os.path.exists(p):
        print('anchor file not staged:', f)
        bad = 1
        continue
    lines = open(p).read().split('\n')
    hits = 0
    for i, l in enumerate(lines):
        if text in l and '__CPROVER_cover' not in l:
            s = l.lstrip()
            ind = l[:len(l) - len(s)]
            if re.match(r'^return\s*;', s):
                lines[i] = ind + re.sub(r'^return\s*;', '{ __CPROVER_cover(1); return; }', s, count=1)
            elif re.match(r'^return(?:\s|\()', s):
                lines[i] = ind + 'return __CPROVER_cover(1), ' + s[6:].lstrip()
            else:
                lines[i] = ind + '__CPROVER_cover(1), ' + s
            hits += 1
    print('anchor %r (%s): %d line(s)' % (text, f, hits))
    if hits == 0:
        bad = 1
    open(p, 'w').write('\n'.join(lines))
sys.exit(bad)
P
inst_rc=$? || inst_rc=$?

w=$S/work
CBMC_DRY=1 CBMC_WORKDIR=$w CBMC_OVERRIDE_DIR=$S sh "$HERE/cbmc.sh" "$T" > "$S/dry.out" 2>&1 || {
	cat "$S/dry.out" >&2
	exit 2
}
if [ ! -f "$w/model.gb" ]; then
	tail -15 "$S/dry.out" >&2
	exit 2
fi

TMO=300
[ -f "$T/timeout" ] && TMO=$(sed -n 1p "$T/timeout")
TMO=${CBMC_TIMEOUT:-$TMO}
MEMMB=${CBMC_MEMLIMIT_MB:-6000}
OPTS="$(cat "$T/opts" | tr '\n' ' ') --object-bits 12"

crc=0
(
	ulimit -v $((MEMMB * 1024)) 2>/dev/null || true
	exec timeout "$TMO" cbmc --no-standard-checks --unwindset vsnprintf.1:17 \
	    "$w/model.gb" $OPTS "$@" --cover cover --slice-formula
) > "$S/cov.out" 2>&1 || crc=$?

if [ $crc -ne 0 ] && [ $crc -ne 10 ]; then
	tail -20 "$S/cov.out" >&2
	echo "anchors.sh: cbmc exited with $crc" >&2
	exit 2
fi

grep -E '^\[.*\] .*(SATISFIED|FAILED)$' "$S/cov.out" || true
if [ "${inst_rc:-0}" -ne 0 ] || grep -qE '^\[.*\] .*FAILED$' "$S/cov.out" ||
    ! grep -qE '^\[.*\] .*SATISFIED$' "$S/cov.out"; then
	exit 1
fi
exit 0
