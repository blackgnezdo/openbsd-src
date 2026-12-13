#!/bin/sh
# $OpenBSD$
#
# Copyright (c) 2026 Chris Cappuccio
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

set -eu
[ "$#" -eq 3 ] || {
	echo "usage: run-regress.sh bindir temporary-parent coherence-policy" >&2
	exit 1
}
bindir=$1
parent=$2
coherence=$3
export LC_ALL=C
parent=$(cd "$parent" && pwd -P)
d=$(mktemp -d "$parent/upc-bench.XXXXXXXX")
trap 'rm -rf "$d"' EXIT
trap 'exit 1' HUP INT TERM

scope=$("$bindir/bench-scope" "$d" "$coherence")
echo "UPC_BENCH_SCOPE $scope"
for mode in stat open miss create rename; do
	for sharing in private shared; do
		"$bindir/nsstorm" -m "$mode" -p "$sharing" -t 2 -n 32 \
		    -s 1 "$d/ns"
	done
done
echo "UPC_BENCH_NAMESPACE PASS cases=10"

case "$scope" in
*' decision=required '*)
	"$bindir/mmapmix" -b 64 -r 2 -s 1 "$d/mix"
	"$bindir/mmapmix" -R -b 64 -r 2 -s 1 "$d/mix"
	echo "UPC_BENCH_MMAPMIX PASS cases=2 $scope"
	;;
*' reason=stock-ffs'|*' reason=stock-nfs-buffer')
	echo "UPC_BENCH_MMAPMIX SKIP $scope"
	echo "reason: legacy buffer and VM caches do not promise mmap/pread/pwrite coherence; see KNOWN-STOCK-FAILURES.txt"
	;;
*' reason=nfs-mount-mode-unverified')
	echo "UPC_BENCH_MMAPMIX SKIP $scope"
	echo "reason: existing NFS mount mode is unknown; use COHERENCE=nfs-logical or nfs-buffer from its mount-time configuration"
	;;
*' reason=kernel-capability-unavailable')
	echo "UPC_BENCH_MMAPMIX SKIP $scope"
	echo "reason: this kernel does not expose the VFS capability interface needed to establish the UPC coherence contract"
	;;
*' reason=outside-upc-contract')
	echo "UPC_BENCH_MMAPMIX SKIP $scope"
	echo "reason: this filesystem is outside the series' UPC coherence contract"
	;;
*)
	echo "invalid scope result: $scope" >&2
	exit 1
	;;
esac
