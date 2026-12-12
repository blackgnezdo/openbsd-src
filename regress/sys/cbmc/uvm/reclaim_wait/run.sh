#!/bin/sh
# O3 model: tree is VIOLATED (LIVE), fix.diff is VERIFIED at 38 calls.
cd "$(dirname "$0")"
echo "tree (expect LIVE FAILURE):"
cbmc model.c -DNCALLS=60 --unwind 62 --object-bits 12 | grep -E 'FAILURE|^VERIFICATION'
echo "fix (expect SUCCESSFUL):"
cbmc model.c -DFIX -DNCALLS=38 --unwind 40 --object-bits 12 | grep -E 'FAILURE|^VERIFICATION'
