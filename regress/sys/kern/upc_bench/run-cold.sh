#!/bin/sh
# $OpenBSD$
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
export LC_ALL=C
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P)
helper=${COLDREAD:-$here/coldread}

fail()
{
	echo "run-cold: $*" >&2
	exit 1
}

usage()
{
	cat >&2 <<'EOF'
usage: run-cold.sh prepare new-data-directory bytes-per-dataset
       run-cold.sh cold|warm mountpoint data disk new-output case [args]
cases: seq [block=4096], independent [block=4096], dup [block=4096]
       trace [block=4096 [calls=256]], cp, tar, grep
       refault hot-bytes pressure-bytes cycles [block=65536]
refault is a staged pressure experiment, not a one-pass cold metric.
The cold mode performs a real unmount/mount of the named dedicated FFS.
EOF
	exit 1
}

[ "$(uname -s)" = OpenBSD ] || fail 'NOT_RUN: native OpenBSD required'
[ -x "$helper" ] || fail "build coldread first: $helper"
[ "$#" -ge 1 ] || usage
mode=$1
shift

if [ "$mode" = prepare ]; then
	[ "$#" -eq 2 ] || usage
	data=$1
	bytes=$2
	case "$bytes" in ''|*[!0-9]*) fail 'bytes must be decimal' ;; esac
	# Bound shell arithmetic before division on a 64-bit native shell.
	[ "${#bytes}" -le 12 ] || fail 'preparation is limited to 999999999999 bytes'
	[ "$bytes" -ge 65536 ] || fail 'dataset must be at least 65536 bytes'
	[ ! -e "$data" ] || fail 'preparation requires a new directory'
	mkdir "$data"
	mkdir "$data/tree"
	"$helper" prepare "$data/stream" "$bytes"
	part=$((bytes / 16))
	i=0
	while [ "$i" -lt 16 ]; do
		"$helper" prepare "$data/tree/file-$i" "$part"
		i=$((i + 1))
	done
	{
		printf 'UPC_COLD_DATASET version=1 stream_bytes=%s tree_bytes=%s\n' \
		    "$bytes" "$((part * 16))"
		uname -a
		date -u
		sha256 "$data/stream" "$data"/tree/file-*
	} > "$data/PREPARATION.txt"
	chmod 444 "$data/stream" "$data"/tree/file-* "$data/PREPARATION.txt"
	sync
	echo 'Prepared dense data. No cold observation has been performed.'
	echo 'Keep this layout for each kernel; do not regenerate between kernels.'
	exit 0
fi

case "$mode" in cold|warm) ;; *) usage ;; esac
[ "$#" -ge 5 ] || usage
requested_mount=$1
data=$2
drive=$3
out=$4
case_name=$5
shift 5
case "$drive" in ''|*[!a-zA-Z0-9]*) fail 'disk must be one device name' ;; esac
[ -d "$data/tree" ] && [ -f "$data/PREPARATION.txt" ] || \
    fail 'prepared dataset is missing'
data=$(CDPATH= cd -- "$data" && pwd -P)
requested_mount=$(CDPATH= cd -- "$requested_mount" && pwd -P)
actual_mount=$("$helper" scope "$data" mount)
actual_source=$("$helper" scope "$data" from)
[ "$actual_mount" = "$requested_mount" ] || fail 'mountpoint mismatch'
[ "$actual_mount" != / ] || fail 'the root filesystem is not a test target'
[ "$("$helper" scope "$data" type)" = ffs ] || fail 'dedicated FFS required'
[ ! -e "$out" ] || fail 'output directory must be new'

# Validate workload arguments before doing a mount operation.
block=4096
calls=256
case "$case_name" in
seq|independent|dup)
	[ "$#" -le 1 ] || usage
	block=${1:-4096}
	;;
trace)
	[ "$#" -le 2 ] || usage
	block=${1:-4096}
	calls=${2:-256}
	;;
cp|tar|grep)
	[ "$#" -eq 0 ] || usage
	;;
refault)
	[ "$#" -ge 3 ] && [ "$#" -le 4 ] || usage
	hot=$1
	pressure=$2
	cycles=$3
	block=${4:-65536}
	for value in "$hot" "$pressure" "$cycles"; do
		case "$value" in ''|*[!0-9]*) fail 'refault arguments must be decimal' ;; esac
		[ "${#value}" -le 12 ] && [ "$value" -gt 0 ] || fail 'refault range'
	done
	[ "$cycles" -le 16 ] || fail 'at most sixteen cycles'
	;;
*) usage ;;
esac
for value in "$block" "$calls"; do
	case "$value" in ''|*[!0-9]*) fail 'read arguments must be decimal' ;; esac
	[ "${#value}" -le 7 ] && [ "$value" -gt 0 ] || fail 'read argument range'
done
[ "$block" -le 1048576 ] && [ "$calls" -le 4096 ] || fail 'read argument range'

mkdir "$out"
out=$(CDPATH= cd -- "$out" && pwd -P)
for path in "$out" "$here" "$PWD" "$(dirname -- "$helper")"; do
	[ "$("$helper" scope "$path" mount)" != "$actual_mount" ] || \
	    fail 'output, working directory and tools must be outside test filesystem'
done
"$helper" disk "$drive" setup observed > "$out/disk-setup.txt"
{
	uname -a
	date -u
	sysctl hw.ncpu hw.ncpuonline hw.physmem kern.boottime kern.bufcachepercent
	mount
	df -k "$data" "$out"
	printf 'mode=%s case=%s disk=%s mount=%s data=%s\n' \
	    "$mode" "$case_name" "$drive" "$actual_mount" "$data"
	printf 'block=%s calls=%s\n' "$block" "$calls"
	if [ "$case_name" = refault ]; then
		printf 'hot=%s pressure=%s cycles=%s\n' "$hot" "$pressure" "$cycles"
	fi
} > "$out/system.txt"

if [ "$mode" = cold ]; then
	[ "$(id -u)" -eq 0 ] || fail 'cold reset needs root for this mount'
	{
		date -u
		printf 'UNMOUNT %s\n' "$actual_mount"
		umount "$actual_mount"
		printf 'MOUNT %s\n' "$actual_mount"
		mount "$actual_mount"
		date -u
		echo 'BOUNDARY successful-unmount-mount'
	} > "$out/reset.txt" 2>&1
	[ "$("$helper" scope "$data" mount)" = "$actual_mount" ] || \
	    fail 'mount did not return the requested filesystem'
	[ "$("$helper" scope "$data" type)" = ffs ] || fail 'remounted type changed'
	[ "$("$helper" scope "$data" from)" = "$actual_source" ] || \
	    fail 'remounted source device changed'
else
	# Warm runs are labeled separately. They are never cold rows.
	if [ "$case_name" = grep ]; then
		for file in "$data"/tree/file-*; do
			"$helper" scan "$file" 1048576
		done
	else
		"$helper" scan "$data/stream" 1048576
	fi > "$out/warmup.txt"
fi

# Metadata only after reset (never sha256, cat, mmap, or pre-read the input).
if [ "$case_name" = grep ]; then
	expected=0
	for file in "$data"/tree/file-*; do
		n=$("$helper" length "$file")
		expected=$((expected + n))
	done
else
	expected=$("$helper" length "$data/stream")
fi
if [ "$case_name" = trace ]; then
	expected=$((block * calls))
fi
printf '%s\n' "$expected" > "$out/expected-bytes.txt"
vmstat -s > "$out/vmstat-before.txt"
"$helper" disk "$drive" idle before > "$out/disk-idle-before.txt"
sleep 1
"$helper" disk "$drive" idle after > "$out/disk-before.txt"

run_case()
{
	case "$case_name" in
	seq) "$helper" scan "$data/stream" "$block" ;;
	independent|dup) "$helper" "$case_name" "$data/stream" "$block" ;;
	trace) "$helper" trace "$data/stream" "$block" "$calls" "$drive" ;;
	cp) cp "$data/stream" /dev/null ;;
	tar) tar -cf /dev/null -C "$data" stream ;;
	grep)
		status=0
		grep -r -F -c 'UPC_COLD_NONMATCH_needle' "$data/tree" || status=$?
		[ "$status" -eq 1 ] || fail "grep expected no match, status=$status"
		;;
	refault)
		"$helper" refault "$data/stream" "$hot" "$pressure" \
		    "$cycles" "$block" "$drive"
		;;
	esac
}

status=0
(time -p run_case) > "$out/workload.txt" 2> "$out/time-and-errors.txt" || status=$?
printf '%s\n' "$status" > "$out/status.txt"
"$helper" disk "$drive" measured after > "$out/disk-after.txt"
sleep 1
"$helper" disk "$drive" tail after > "$out/disk-tail.txt"
vmstat -s > "$out/vmstat-after.txt"
evidence_status=0
awk -v expected="$expected" -v mode="$mode" -v workload="$case_name" \
    -v status="$status" -f "$here/summarize-cold.awk" \
    "$out/disk-idle-before.txt" "$out/disk-before.txt" \
    "$out/disk-after.txt" "$out/disk-tail.txt" > "$out/summary.txt" || evidence_status=$?
cat "$out/summary.txt"
[ "$status" -eq 0 ] || exit "$status"
exit "$evidence_status"
