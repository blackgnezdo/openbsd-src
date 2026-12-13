#!/bin/ksh
set -eu
bindir=$1
case ${2:-isolation} in
isolation|ordinary) helper=isolation; fault_sector=0 ;;
cluster|cluster-rewrite) helper=cluster; fault_sector=9 ;;
snapshot) helper=snapshot; fault_sector=snapshot ;;
*) exit 1 ;;
esac
tmp=$(mktemp -d "${TMPDIR:-/tmp}/upc-isolation.XXXXXXXX")
vnd= mounted= target=
cleanup() {
	rc=$?
	trap - EXIT
	set +e
	if [ -n "$vnd" ]; then vnconfig -u "$vnd" || rc=1; fi
	if [ -n "$mounted" ]; then umount "$tmp/mnt" || rc=1; fi
	if [ -n "$target" ]; then kill "$target" 2>/dev/null; wait "$target" 2>/dev/null; fi
	if mount | grep -Fq " on $tmp/mnt "; then
		echo "test mount still present at $tmp/mnt" >&2
		rc=1
	else
		rm -rf "$tmp"
	fi
	exit "$rc"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkdir "$tmp/files" "$tmp/mnt"
dd if=/dev/urandom of="$tmp/files/data" bs=16384 count=32 2>/dev/null
dd if="$tmp/files/data" of="$tmp/marker" bs=512 count=1 skip=64 2>/dev/null
makefs -t ffs -s 16m -o bsize=16384,fsize=2048 "$tmp/disk" "$tmp/files"
# Check a fresh disk signature before mounting the newly attached unit.
dd if=/dev/urandom of="$tmp/nonce" bs=16 count=1 2>/dev/null
dd if="$tmp/nonce" of="$tmp/disk" conv=notrunc 2>/dev/null
if [ "$helper" = snapshot ]; then
	mkfifo "$tmp/held" "$tmp/release"
	exec 3<>"$tmp/held" 4<>"$tmp/release"
fi
before=$(sysctl -n hw.disknames)
"$bindir/vscsidisk" "$tmp/disk" "$tmp/marker" "$fault_sector" >"$tmp/target.log" 2>&1 &
target=$!
disk=
for n in $(jot 30); do
	if ! kill -0 "$target" 2>/dev/null; then cat "$tmp/target.log"; exit 1; fi
	for dev in $(sysctl -n hw.disknames | tr ',' '\n' | sed -n 's/^\(sd[0-9][0-9]*\):.*/\1/p'); do
		case ",$before," in *",$dev:"*) continue;; esac
		if dd if="/dev/r${dev}c" bs=512 count=1 2>/dev/null | dd bs=16 count=1 2>/dev/null | cmp -s - "$tmp/nonce"; then
			disk=$dev
			break 2
		fi
	done
	sleep 1
done
if [ -z "$disk" ]; then cat "$tmp/target.log"; echo "fixture disk did not attach" >&2; exit 1; fi
mount -t ffs "/dev/${disk}c" "$tmp/mnt"
mounted=yes
sector=$(awk '/^backing data sector [0-9]+$/ { print $4 }' "$tmp/target.log")
if [ "$helper" = snapshot ]; then
	rc=0
	"$bindir/snapshot" "$tmp/mnt/data" "/dev/r${disk}c" "$sector" || rc=1
	cat "$tmp/target.log"
	grep -qx 'held write persisted first 16384 bytes' "$tmp/target.log"
	umount "$tmp/mnt"
	mounted=
	mount -t ffs "/dev/${disk}c" "$tmp/mnt"
	mounted=yes
	"$bindir/snapshot" remounted "$tmp/mnt/data" || rc=1
	exit "$rc"
fi
rc=0
mode=${2:-isolation}
if [ "$mode" = ordinary ]; then
	writer="$tmp/mnt/data"
else
	vnd=$(vnconfig "$tmp/mnt/data")
	writer="/dev/r${vnd}c"
fi
set -- "$writer" "$tmp/mnt/data" "/dev/r${disk}c" "$sector"
if [ "$mode" = cluster-rewrite ]; then set -- "$@" rewrite; fi
"$bindir/$helper" "$@" || rc=1
cat "$tmp/target.log"
test "$(grep -c '^one medium error at file-data sector [0-9][0-9]*$' "$tmp/target.log")" = 1
if [ "$mode" = ordinary ]; then
	set -- "$tmp/mnt/sparse" "/dev/r${disk}c" 32768
	"$bindir/growth" write "$@" || rc=1
	umount "$tmp/mnt"
	mounted=
	mount -t ffs "/dev/${disk}c" "$tmp/mnt"
	mounted=yes
	"$bindir/growth" remounted "$@" || rc=1
fi
if [ "$helper" = cluster ]; then
	awk -v sector="$sector" -v fault="$((sector + fault_sector))" '
	    $1 == "reject" && $2 == "WRITE" {
		if ($3 == sector && $4 == 16384 &&
		    $3 <= fault && fault < $3 + $4 / 512)
			seen++
	    }
	    $1 == "one" && $2 == "medium" && $NF == fault { rejected++ }
	    $1 == "retry" && $2 == "WRITE" {
		for (s = sector; s < sector + 32; s++)
			if ($3 <= s && s < $3 + $4 / 512)
				written[s] = 1
	    }
	    END {
		for (s = sector; s < sector + 32; s++)
			if (!(s in written)) exit 1
		exit seen != 1 || rejected != 1
	    }
	' "$tmp/target.log" || rc=1
fi
exit "$rc"
