#!/bin/sh
# Run kern/reap_wait and check the results.  Exit status 0 if all are
# as expected.
#   tree	the tree
#   patch	with patch.diff (allproc_lock around the reaper's and
#		dowait6's work on a process)
#   narrow	with patch.diff and narrow.diff (the lock released in
#		process_zap once the process is off the lists)
#   mvs2	with mvs2.diff alone (mvs's second version: both of the above,
#		proc_finish_wait folded into dowait6)
# in these settings:
#   _r		main is the reaper (MAIN 0)
#   _w		main waits, a second thread of the parent too (MAIN 1)
#   _o		main is the original parent of a traced process (MAIN 2)
#   _z _t	pr is PS_NOZOMBIE / traced (SCEN); _b: pr second in the list
#   _conc _fuse	WAITCHECK 1 / 2
# Mutants of patch.diff: noreaper, nowait (one side without the lock),
# leak (a return without rw_exit_write), recurse (proc_finish_wait takes
# the lock again), mutex (the lock taken with ps_mtx held), nozombie (the
# lock dropped and taken again, and PS_WAITEVENT cleared, after the walk).
# Mutant of narrow.diff: keep (process_zap releases after the vrele).
# Mutants of mvs2.diff: leaknw, leaktr (no release with WNOWAIT, or when
# the process goes back to its parent), twice (dowait6 releases after
# process_zap too), late (as keep).
# usage: [J=n] [ONLY=regex] sh run.sh	(from anywhere inside the tree; n runs
#	at a time, default 3; only the checks whose names match)
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# one line in this pipe for each run that may start
mkfifo "$tmp/run" && exec 9<>"$tmp/run" || exit 2
i=0
while [ $i -lt ${J:-3} ]; do echo >&9; i=$((i + 1)); done
f=kern_exit.c
mkdir "$tmp/patch" "$tmp/narrow" "$tmp/mvs2"
cp "$top/sys/kern/$f" "$tmp/mvs2/"
(cd "$tmp/mvs2" && patch -s $f < "$T/mvs2.diff") || exit 2
cp "$top/sys/kern/$f" "$tmp/patch/"
(cd "$tmp/patch" && patch -s $f < "$T/patch.diff") || exit 2
cp "$tmp/patch/$f" "$tmp/narrow/"
(cd "$tmp/narrow" && patch -s $f < "$T/narrow.diff") || exit 2

# mutant <name> <patch or narrow> <perl substitution, on the whole file>
mutant()
{
	mkdir "$tmp/$1"
	perl -0pe "$3" "$tmp/$2/$f" > "$tmp/$1/$f"
	cmp -s "$tmp/$2/$f" "$tmp/$1/$f" &&
	    { echo "mutant $1 is the unchanged file"; exit 2; }
}
en='rw_enter_write\(&allproc_lock\);\n'
ex='rw_exit_write\(&allproc_lock\);\n'
mutant noreaper patch "s/\t\t\t$en(\t\t\tKERNEL_LOCK)/\$1/;
    s/(\t\t\tKERNEL_UNLOCK\(\);\n)\t\t\t$ex/\$1/"
mutant nowait patch "s/(nfound = 0;\n)\t$en/\$1/;
    s/(\ndowait6\(.*?\n}\n)/(\$1 =~ s|\t+$ex||gr)/se"
mutant leak patch "s/(proc_finish_wait\(q, pr\);\n)\t\t\t$ex/\$1/"
mutant recurse patch \
    's/(\t\tscheduler_wait_hook)/\trw_enter_write(&allproc_lock);\n$1/'
mutant mutex patch "s/\t\t\t$en(\t\t\tKERNEL_LOCK\(\);\n)/\$1\t\t\tmtx_enter(&pr->ps_mtx);\n\t\t\trw_enter_write(&allproc_lock);\n\t\t\tmtx_leave(&pr->ps_mtx);\n/"
mutant nozombie patch "s/(\t$ex)(\t\/\*\n\t \* Look in the orphans)/\$1\trw_enter_write(&allproc_lock);\n\tatomic_clearbits_int(&q->p_p->ps_flags, PS_WAITEVENT);\n\$1\$2/"
mutant keep narrow "s/\trw_exit_write\(&allproc_lock\);\n(\n\t\/\*\n\t \* Decrement.*?vrele\(otvp\);\n)/\$1\trw_exit_write(&allproc_lock);\n/s"
mutant leaknw mvs2 "s/(if \(options & WNOWAIT\) \{\n\t+mtx_leave\(&pr->ps_mtx\);\n)\t+$ex/\$1/"
mutant leaktr mvs2 "s/(wakeup\(tr\);\n)\t+$ex/\$1/"
mutant twice mvs2 "s/(process_zap\(pr\);\n)(\t\t\t\}\n\n\t\t\treturn)/\$1\t\t\t\trw_exit_write(&allproc_lock);\n\$2/"
mutant late mvs2 "s/\trw_exit_write\(&allproc_lock\);\n(\n\t\/\*\n\t \* Decrement.*?vrele\(otvp\);\n)/\$1\trw_exit_write(&allproc_lock);\n/s"

# target <name> <MAIN> <SCEN> <PRFIRST> <WAITCHECK> <text to reach>...
target()
{
	d=$tmp/t_$1
	mkdir "$d"
	for x in "$T"/*; do [ -f "$x" ] && cp "$x" "$d/"; done
	{ echo "#define MAIN $2"; echo "#define SCEN $3"
	    echo "#define PRFIRST $4"; echo "#define WAITCHECK $5"
	    cat "$T/harness.c"; } > "$d/harness.c"
	shift 5
	echo "kern_exit.c:knote_processexit(pr);" > "$d/must_reach"
	for x; do echo "kern_exit.c:$x" >> "$d/must_reach"; done
}
zap='vrele(otvp);'
fin='ruadd(rup, pr->ps_ru);'
target r 0 0 1 0 'wakeup(pr->ps_pptr);'
target r_z 0 1 1 0 "$zap"
target r_t 0 2 1 0 'wakeup(pr->ps_pptr);'
target w 1 0 1 0 "$fin" "$zap" 'goto loop;' 'return (ECHILD);'
target w_b 1 0 0 0 "$fin" "$zap" 'goto loop;' 'return (ECHILD);'
target w_z 1 1 1 0 "$zap" 'return (ECHILD);'
target w_t 1 2 1 0 'wakeup(tr);' 'goto loop;'
target o_t 2 2 1 0 "$fin" "$zap" 'wakeup(tr);' 'goto loop;'
target r_z_conc 0 1 1 1 "$zap"
target w_conc 1 0 1 1 "$fin" "$zap"
target r_z_fuse 0 1 1 2 "$zap"
target w_fuse 1 0 1 2 "$fin" "$zap"
n=0

# check <name> <target> <override dir or ""> <expected RESULT>
#     <assertion that must fail or "">
# in the background, J at a time; the output is printed at the end
check()
{
	echo "$1" | grep -q "${ONLY:-.}" || return 0
	read token <&9
	n=$((n + 1))
	{ check1 "$@" > "$tmp/$(printf %02d $n).res"; echo >&9; } &
}
# loops <kern_exit.c> <target>: without proc_finish_wait, dowait6 has two
# macros' do { } while (0) first; renumber its loops
loops()
{
	grep -q proc_finish_wait\( "$1" && return
	sed -e 's/dowait6\.2:/dowait6.4:/' -e 's/dowait6\.1:/dowait6.3:/' \
	    -e 's/dowait6\.0:/dowait6.2:/' "$2/opts" > "$2/opts.new"
	mv "$2/opts.new" "$2/opts"
}
check1()
{
	out=$tmp/$1.out
	d=$tmp/c_$1
	cp -R "$tmp/t_$2" "$d"
	[ -n "$3" ] && loops "$tmp/$3/$f" "$d"
	nc=$([ "$4" = VERIFIED ] || echo 1)
	if [ -n "$3" ]; then
		CBMC_TIMEOUT=600 CBMC_NO_COVER=$nc \
		    CBMC_OVERRIDE_DIR=$tmp/$3 \
		    sh "$C/cbmc.sh" "$d" > "$out" 2>&1
	else
		CBMC_NO_COVER=$nc sh "$C/cbmc.sh" "$d" > "$out" 2>&1
	fi
	got=$(sed -n 's/^RESULT: //p' "$out")
	if [ "$got" = "$4" ] &&
	    { [ -z "$5" ] || grep -q "$5.*: FAILURE" "$out"; }
	then
		echo "ok   $1: $got${5:+ ($5)}"
	else
		echo "FAIL $1: $got"
		grep 'FAILURE\|UNREACHED' "$out" | sed 's/^/	/'
	fi
}

uaf='deallocated dynamic object in pr->ps_flags'
rel='locks released'
own='allproc_lock released by its owner'
vr='wait4 blocked behind a sleeping vrele'
uid='wait4 blocked behind a sleeping chgproccnt'
dead='deadlock: daemon waits'
check narrow_w_t w_t narrow VERIFIED
check narrow_o_t o_t narrow VERIFIED
check tree_r r "" VIOLATED "$uaf"
for x in r r_z r_t w w_b w_z; do
	check patch_$x $x patch VERIFIED
	check narrow_$x $x narrow VERIFIED
done
check patch_w_t w_t patch VERIFIED
check patch_o_t o_t patch VERIFIED
for x in r_z w; do
	check patch_${x}_conc ${x}_conc patch VIOLATED "$vr"
	check patch_${x}_uid ${x}_conc patch VIOLATED "$uid"
	check patch_${x}_fuse ${x}_fuse patch VIOLATED "$dead"
	check narrow_${x}_conc ${x}_conc narrow VERIFIED
	check narrow_${x}_fuse ${x}_fuse narrow VERIFIED
done
for x in r r_z r_t w w_b w_z w_t o_t r_z_conc r_z_fuse w_conc w_fuse; do
	check mvs2_$x $x mvs2 VERIFIED
done
check leaknw w leaknw VIOLATED "$rel"
check leaktr w_t leaktr VIOLATED "$rel"
check twice w twice VIOLATED "$own"
check late w_fuse late VIOLATED "$dead"
check noreaper r noreaper VIOLATED "$uaf"
check nowait r nowait VIOLATED "$uaf"
check leak w leak VIOLATED "$rel"
check recurse w recurse VIOLATED 'allproc_lock entered by its owner'
check mutex r mutex VIOLATED 'no mutex held at a sleep'
check nozombie w nozombie VIOLATED 'sleeps with a zombie child to report'
check keep r_z_fuse keep VIOLATED "$dead"
wait
cat "$tmp"/*.res
[ $(cat "$tmp"/*.res | grep -c "^ok ") -eq $n ]
