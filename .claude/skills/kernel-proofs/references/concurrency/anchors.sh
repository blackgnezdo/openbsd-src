#!/bin/sh
# anchors.sh TARGET OVERRIDE_DIR [OPTS...]
# Are TARGET's must_reach anchors reachable?  For models too large for
# cbmc.sh's location coverage (--cover location: 158k goals took hours).
#
# Copies OVERRIDE_DIR (the kernel files the target compiles) to a scratch
# directory, prefixes __CPROVER_cover(1) to every line matching an anchor
# (as a comma expression, so an unbraced if keeps one statement), builds
# the model with CBMC_DRY and runs cbmc --cover cover: one goal per
# anchor.  Run from regress/sys/cbmc.  OPTS go to cbmc (the target's
# opts file is added).  Output: one SATISFIED/FAILED line per goal.
# An anchor line that matches nothing or several lines is reported.
t=${1:?target}; od=${2:?override dir}; shift 2
T=$(cd "$t" && pwd)
S=$(mktemp -d)
cp "$od"/*.[ch] "$S"/ 2>/dev/null
python3 -I - "$S" "$T/must_reach" <<'P'
import sys, os
d, mr = sys.argv[1], sys.argv[2]
for a in open(mr).read().split('\n'):
    if not a:
        continue
    f, text = a.split(':', 1)
    p = os.path.join(d, f)
    if not os.path.exists(p):
        print('anchor file not in override dir:', f)
        continue
    lines = open(p).read().split('\n')
    hits = 0
    for i, l in enumerate(lines):
        if text in l and '__CPROVER_cover' not in l:
            s = l.lstrip(); ind = l[:len(l) - len(s)]
            if s.startswith('return '):
                lines[i] = ind + 'return __CPROVER_cover(1), ' + s[7:]
            else:
                lines[i] = ind + '__CPROVER_cover(1), ' + s
            hits += 1
    print('anchor %r: %d line(s)' % (text, hits))
    open(p, 'w').write('\n'.join(lines))
P
w=$S/work
CBMC_DRY=1 CBMC_WORKDIR=$w CBMC_OVERRIDE_DIR=$S sh cbmc.sh "$T" > "$S/dry.out" 2>&1
if [ ! -f "$w/model.gb" ]; then tail -5 "$S/dry.out"; rm -rf "${S:?}"; exit 2; fi
cbmc --no-standard-checks "$w/model.gb" $(cat "$T/opts") "$@" \
    --cover cover --slice-formula 2>&1 | grep -E '^\[.*\] .*(SATISFIED|FAILED)$'
rm -rf "${S:?}"
