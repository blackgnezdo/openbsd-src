#!/bin/sh
set -eu
prog=$1
work=$(mktemp -d "${MSYNC_TEST_DIR:-$(pwd)}/msync.XXXXXXXX")
mkdir "$work/mnt"
cleanup()
{
	if mount | awk -v m="$work/mnt" '$3 == m { found=1 } END { exit !found }'
	then
		umount "$work/mnt" || return
	fi
	rm -f "$work/backing"
	rmdir "$work/mnt" "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
"$prog" "$work/mnt" "$work/backing"
