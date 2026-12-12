# Compile the checkout's production functions against recording I/O operations.
set -eu
extract() {
	awk -v name="$1" '/^[_a-zA-Z]/ {
		if (index($0, name "(") == 1) { print prev; found++; emit=1 }
	}
	emit { print }
	/^}/ && emit { emit=0; closed++ }
	{ prev=$0 }
	END { if (found != 1 || closed != 1) exit 1 }' "$2"
}
# Keep each complete source notice once before the extracted functions.
awk '
function finish() {
	if (!found || incomment) {
		print file ": missing or incomplete notice" > "/dev/stderr"
		failed = 1
	}
}
FNR == 1 {
	if (NR != 1)
		finish()
	file = FILENAME
	header = 1
	found = 0
	incomment = 0
}
header {
	if (!incomment) {
		if ($0 ~ /^[ \t]*$/)
			next
		if ($0 !~ /^[ \t]*\/\*/) {
			header = 0
			next
		}
		incomment = 1
		block = ""
	}
	block = block $0 "\n"
	if ($0 ~ /\*\//) {
		incomment = 0
		if (block ~ /Copyright/) {
			if (block !~ /(THIS|THE) SOFTWARE IS PROVIDED/ ||
			    (block !~ /Redistribution and use/ &&
			    block !~ /Permission to use, copy, modify/)) {
				print file ": incomplete notice" > "/dev/stderr"
				failed = 1
			}
			found++
			if (!seen[block]++)
				notices[++count] = block
		}
	}
}
END {
	finish()
	if (failed)
		exit 1
	for (i = 1; i <= count; i++)
		printf "%s\n", notices[i]
}' "$1/ufs/ufs/ufs_bmap.c" "$1/ufs/ffs/ffs_page_vnops.c"
extract ufs_getlbns "$1/ufs/ufs/ufs_bmap.c"
extract ffs_sync_indirect_range "$1/ufs/ffs/ffs_page_vnops.c"
extract ffs_sync_data_range "$1/ufs/ffs/ffs_page_vnops.c"
extract ffs_sync_written "$1/ufs/ffs/ffs_page_vnops.c"
