# Exercise each native FFS format in private, dynamically assigned vnd units.
set -eu
helper=$1
tmp=$(mktemp -d "${TMPDIR:-/tmp}/upc-indirect.XXXXXXXX")
outer= inner= mounted=
cleanup() {
	status=$?
	trap - EXIT HUP INT TERM
	set +e
	[ -z "$inner" ] || vnconfig -u "$inner" || exit 1
	[ -z "$mounted" ] || umount "$tmp/mnt" || exit 1
	[ -z "$outer" ] || vnconfig -u "$outer" || exit 1
	rm -rf "$tmp"
	exit "$status"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkdir "$tmp/mnt"
for fmt in 1 2; do
	image=$tmp/outer$fmt.img
	file=$tmp/mnt/backing
	dd if=/dev/zero of="$image" bs=1m count=32 2>/dev/null
	outer=$(vnconfig "$image")
	raw=/dev/r${outer}c
	"$helper" identity "$fmt" "$image" "$raw"
	newfs -O "$fmt" -b 8192 -f 1024 "$raw"
	mount "/dev/${outer}c" "$tmp/mnt"
	mounted=yes
	"$helper" init "$fmt" "$file"
	umount "$tmp/mnt"
	mounted=
	mount -o async "/dev/${outer}c" "$tmp/mnt"
	mounted=yes
	"$helper" before "$fmt" "$file" "$raw" "$image"
	"$helper" prepare "$fmt" "$file"
	inner=$(vnconfig "$file")
	"$helper" write "$fmt" "$file" "/dev/r${inner}c"
	"$helper" returned "$fmt" "$file" "$raw" "$image"
	vnconfig -u "$inner"
	inner=
	umount "$tmp/mnt"
	mounted=
	mount -o ro "/dev/${outer}c" "$tmp/mnt"
	mounted=yes
	"$helper" read "$fmt" "$file"
	umount "$tmp/mnt"
	mounted=
	vnconfig -u "$outer"
	outer=
	echo "FFS$fmt: both raw indirect children and data visible at provider return; remount matched"
done
