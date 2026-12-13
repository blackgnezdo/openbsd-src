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
[ "$#" -ge 1 ] && [ "$#" -le 3 ] || {
	echo "usage: run-bench.sh dir [seconds [coherence-policy]]" >&2
	exit 1
}
dir=$1
secs=${2:-10}
coherence=${3:-auto}
here=$(cd "$(dirname "$0")" && pwd -P)
export LC_ALL=C

echo "# $(uname -a)"
echo "# $(sysctl -n hw.ncpuonline) cpus, $(df -h "$(dirname "$dir")" | tail -1)"

rm -rf "$dir"
mkdir -p "$dir"
trap 'rm -rf "$dir"' EXIT
trap 'exit 1' HUP INT TERM
scope=$("$here/bench-scope" "$dir" "$coherence")
echo "UPC_BENCH_SCOPE $scope"
status=0

for mode in stat open miss create rename; do
	for sharing in private shared; do
		for t in 1 2 4 8 16; do
			if ! "$here/nsstorm" -m "$mode" -p "$sharing" \
			    -t "$t" -s "$secs" "$dir/ns"; then
				echo "# nsstorm failed: $mode $sharing $t"
				status=1
			fi
		done
	done
done

case "$scope" in
*' decision=required '*)
	for r in 1 4 15; do
		if ! "$here/mmapmix" -r "$r" -s "$secs" "$dir/mix"; then
			echo "# mmapmix failed: pwrite writer, $r readers"
			status=1
		fi
		if ! "$here/mmapmix" -R -r "$r" -s "$secs" "$dir/mix"; then
			echo "# mmapmix failed: mmap writer, $r readers"
			status=1
		fi
	done
	;;
*' reason=stock-ffs'|*' reason=stock-nfs-buffer')
	echo "UPC_BENCH_MMAPMIX SKIP $scope"
	echo "reason: legacy buffer and VM caches do not promise mmap/pread/pwrite coherence; see KNOWN-STOCK-FAILURES.txt"
	;;
*' reason=nfs-mount-mode-unverified')
	echo "UPC_BENCH_MMAPMIX SKIP $scope"
	echo "reason: existing NFS mount mode is unknown; select nfs-logical or nfs-buffer from its mount-time configuration"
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
exit "$status"
