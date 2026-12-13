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

# Aggregate counter totals. This does not establish per-page residency.
function invalid(message) {
	print "INVALID_EVIDENCE " message > "/dev/stderr"
	bad = 1
	exit 1
}
function decimal(value) {
	return value ~ /^[0-9]+$/
}
$1 != "UPC_DISK" { invalid("unexpected record") }
{
	n++
	if (n > 4)
		invalid("too many disk snapshots")
	delete row
	for (i = 2; i <= NF; i++) {
		if (split($i, pair, "=") != 2 || pair[1] in row)
			invalid("malformed or duplicate field")
		row[pair[1]] = pair[2]
	}
	if (row["disk"] !~ /^[A-Za-z0-9]+$/ ||
	    !decimal(row["read_bytes"]) || !decimal(row["read_xfers"]) ||
	    !decimal(row["write_bytes"]) || !decimal(row["write_xfers"]) ||
	    !decimal(row["attached_s"]) || !decimal(row["attached_us"]))
		invalid("missing or invalid counter/identity")
	# Native awk uses doubles: reject counters outside exact integer range.
	for (key in row)
		if (key ~ /^(read|write)_(bytes|xfers)$/ &&
		    row[key] + 0 > 9007199254740991)
			invalid("counter exceeds exact awk integer range")
	identity = row["disk"] ":" row["attached_s"] ":" row["attached_us"]
	if ((n == 1 && (row["phase"] != "idle" || row["edge"] != "before")) ||
	    (n == 2 && (row["phase"] != "idle" || row["edge"] != "after")) ||
	    (n == 3 && (row["phase"] != "measured" || row["edge"] != "after")) ||
	    (n == 4 && (row["phase"] != "tail" || row["edge"] != "after")))
		invalid("snapshot phase/order mismatch")
	if (n == 1)
		first = identity
	else if (identity != first)
		invalid("disk changed or was reattached")
	r[n] = row["read_bytes"] + 0
	x[n] = row["read_xfers"] + 0
	w[n] = row["write_bytes"] + 0
	y[n] = row["write_xfers"] + 0
	if (n > 1 && (r[n] < r[n-1] || x[n] < x[n-1] ||
	    w[n] < w[n-1] || y[n] < y[n-1]))
		invalid("counter went backwards")
}
END {
	if (bad)
		exit 1
	if (n != 4)
		invalid("four ordered snapshots required")
	if (!decimal(expected) || expected <= 0 ||
	    expected > 9007199254740991)
		invalid("expected bytes invalid")
	idle = r[2] - r[1]
	read = r[3] - r[2]
	tail = r[4] - r[3]
	qualification = "INCONCLUSIVE"
	if (mode == "warm")
		qualification = "WARM_CONTROL"
	else if (mode == "cold" && status == 0 && workload != "refault" &&
	    idle == 0 && read >= expected)
		qualification = "CONSISTENT_WITH_KERNEL_COLD_PROTOCOL"
	if (workload == "refault")
		qualification = "STAGED_PRESSURE_WORKLOAD"
	if (status != 0)
		qualification = "WORKLOAD_FAILED"
	printf "mode=%s workload=%s status=%s evidence=%s\n", \
	    mode, workload, status, qualification
	printf "expected_bytes=%.0f measured_read_bytes=%.0f read_xfers=%.0f\n", \
	    expected, read, x[3] - x[2]
	printf "idle_read_bytes=%.0f tail_read_bytes=%.0f write_bytes=%.0f\n", \
	    idle, tail, w[3] - w[2]
	print "scope=aggregate_device_layer_not_per_page_or_media_coldness"
	if (qualification == "INCONCLUSIVE")
		exit 2
}
