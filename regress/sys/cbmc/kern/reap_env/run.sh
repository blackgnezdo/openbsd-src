#!/bin/sh
# Run kern/reap_env and check the results.  Exit status 0 if all are as
# expected.
# usage: [J=n] [ONLY=regex] sh run.sh [part]...
# (n runs at a time, default 3; only the runs whose names match)
# parts (default: all):
#   known	the findings, in the tree and with the patches
#   mutants	each has to fail
#   probes	the other thread's action, the reaper and the end of the run
#		are reached (the checks would be vacuous otherwise)
#   patch	allproc_lock (../reap_wait/patch.diff), all positions
#   narrow	the same with ../reap_wait/narrow.diff on top
#   mvs2	the same with ../reap_wait/mvs2.diff alone
#   all	mvs2 with wakeup.diff and nozombie.diff as well
#   exit	pr's own exit1, in the tree and with nozombie.diff
# Names: m<MAIN>s<SCEN>e<ENV>c<NOCLD>n<ACTN>l<ACTLATE>r<REAPN>, see
# harness.c for the values.
T=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$T" rev-parse --show-toplevel) || exit 2
C=$top/regress/sys/cbmc
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# one line in this pipe for each run that may start
mkfifo "$tmp/run" && exec 9<>"$tmp/run" || exit 2
i=0
while [ $i -lt ${J:-3} ]; do echo >&9; i=$((i + 1)); done
k=$top/sys/kern

# kernel <name> <directory of the kern_exit.c to patch> <diff>
kernel()
{
	mkdir "$tmp/$1"
	cp "$2/kern_exit.c" "$tmp/$1/" || exit 2
	(cd "$tmp/$1" && patch -s kern_exit.c < "$3") || exit 2
}
# mutant <name> <file> <perl substitution, on the whole file>
mutant()
{
	mkdir "$tmp/$1"
	cp "$tmp/patch/kern_exit.c" "$tmp/$1/"
	o=$k/$2
	[ "$2" = kern_exit.c ] && o=$tmp/patch/$2
	perl -0pe "$3" "$o" > "$tmp/$1/$2"
	cmp -s "$o" "$tmp/$1/$2" &&
	    { echo "mutant $1 is the unchanged file"; exit 2; }
}
kernel patch "$k" "$T/../reap_wait/patch.diff"
kernel narrow "$tmp/patch" "$T/../reap_wait/narrow.diff"
kernel mvs2 "$k" "$T/../reap_wait/mvs2.diff"
kernel wakeup "$tmp/patch" "$T/wakeup.diff"
kernel nozombie "$k" "$T/nozombie.diff"
# everything together
kernel all1 "$tmp/mvs2" "$T/wakeup.diff"
kernel all "$tmp/all1" "$T/nozombie.diff"
# the exiting parent of a PS_NOZOMBIE process's sibling is not woken
mutant nowake kern_exit.c 's/(process_reparent\(pr, initprocess\);\n)\t\t\tatomic_setbits_int\(&ppr->ps_flags, PS_WAITEVENT\);\n\t\t\twakeup\(ppr\);\n/$1/'
# an exiting original parent, or parent, is still pointed to
mutant orphan kern_exit.c 's/\t\t\tqr->ps_opptr = NULL;\n//'
mutant noreparent kern_exit.c 's/\t\t\t\tprocess_reparent\(qr, initprocess\);\n//'
mutant fork kern_fork.c 's/\tLIST_INSERT_HEAD\(&curpr->ps_children, pr, ps_sibling\);\n//'
mutant attach sys_process.c 's/\t\ttr->ps_opptr = tr->ps_pptr;\n(\t\tprocess_reparent\(tr, p->p_p\);)/$1/'
# half of the fix: only an original parent that is there protects pr
fixed='s/\(\(pr->ps_flags & PS_TRACED\) == 0 \|\|/(pr->ps_opptr == NULL ||/'
mkdir "$tmp/half"
perl -0pe "$fixed" "$tmp/nozombie/kern_exit.c" > "$tmp/half/kern_exit.c"
# the flag never counts for a traced process
mkdir "$tmp/never"
perl -0pe 's/== 0 \|\|\n\t\t    pr->ps_opptr == pr->ps_pptr\)/== 0)/' \
    "$tmp/nozombie/kern_exit.c" > "$tmp/never/kern_exit.c"
for x in half never; do
	cmp -s "$tmp/nozombie/kern_exit.c" "$tmp/$x/kern_exit.c" &&
	    { echo "mutant $x is the unchanged file"; exit 2; }
done
mutant detach sys_process.c 's/\t\tprocess_untrace\(tr\);\n/\t\tatomic_clearbits_int(&tr->ps_flags, PS_TRACED);\n/'

n=0
# check <kernel or tree> <expected> <text that must be a FAILURE or "">
#    <MAIN> <SCEN> <ENV> <NOCLD> <ACTN> <WAITER> [<ACTLATE> [<REAPN>]]
# in the background, J at a time; with def set, that macro is defined.
# <expected> is clean or violated.  Coverage is the probes' task.
check()
{
	name=$1_m$4s$5e$6c$7n$8l${10:-0}r${11:-0}${def:+_$def}
	echo "$name" | grep -q "${ONLY:-.}" || return 0
	read token <&9
	n=$((n + 1))
	{ check1 $n "$@" > "$tmp/$(printf %04d $n).res"; echo >&9; } &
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
	d=$tmp/t_$1 kern=$2 want=$3 text=$4
	shift 4
	mkdir "$d"
	for x in "$T"/*; do [ -f "$x" ] && cp "$x" "$d/"; done
	{ echo "#define MAIN $1"; echo "#define SCEN $2"
	    echo "#define ENV $3"; echo "#define NOCLD $4"
	    echo "#define ACTN $5"; echo "#define WAITER $6"
	    echo "#define ACTLATE ${7:-0}"; echo "#define REAPN ${8:-0}"
	    [ -n "$def" ] && echo "#define $def 1"
	    cat "$T/harness.c"; } > "$d/harness.c"
	[ $kern = tree ] || { loops "$tmp/$kern/kern_exit.c" "$d"
	    CBMC_OVERRIDE_DIR=$tmp/$kern
	    export CBMC_OVERRIDE_DIR; }
	CBMC_TIMEOUT=300 CBMC_NO_COVER=1 CBMC_WORKDIR=$d/w sh "$C/cbmc.sh" "$d" \
	    > "$d/out" 2>&1
	got=$(sed -n 's/^RESULT: //p' "$d/out")
	ok=0
	case "$want,$got" in
	"clean,UNQUALIFIED (no failures"*|violated,VIOLATED) ok=1;;
	esac
	# text: assertions separated by |, all of which have to fail
	while [ -n "$text" ]; do
		grep -q "${text%%|*}.*: FAILURE" "$d/out" || ok=0
		case "$text" in *"|"*) text=${text#*|};; *) text=;; esac
	done
	if [ $ok = 1 ]; then
		echo "ok   $name: $want"
	else
		echo "FAIL $name: $got"
		grep 'FAILURE' "$d/out" | sed 's/^/	/'
	fi
	rm -rf "$d"
}

lost='left asleep with a zombie child to report'
ktrace='child->ps_opptr == child->ps_pptr'
orphan='an orphan is traced by another'
status="the original parent's child becomes a zombie"
acted='probe: acted|probe: end'
all='probe: acted|probe: reaper ran|probe: end'

known()
{
	check tree violated 'deallocated dynamic object in pr->ps_flags' \
	    0 0 1 0 2 3
	# exit1 of a process traced by a non-parent with SA_NOCLDWAIT
	check tree violated "$ktrace" 3 2 0 1 1 0
	check tree violated "$orphan" 3 2 2 1 1 0
	# ... and the tracer exits before the reaper is done
	def=LATEQ
	check tree violated 'qr->ps_opptr == pr' 3 2 2 1 1 0
	def=
	# the tracer exits meanwhile: no panic, but O gets no status
	check tree violated "$status" 3 2 1 1 2 0
	# the original parent is not woken when the tracer exits
	check tree violated "$lost" 2 2 1 0 1 0 1
	for x in patch narrow mvs2; do
		check $x violated "$lost" 2 2 1 0 2 0 0 1
		check $x violated "$lost" 2 2 1 0 2 0 1 2
	done
	for a in 1 2 3; do
		for r in 1 2 3 4 5 6 99; do
			check wakeup clean "" 2 2 1 0 $a 0 0 $r
		done
		check wakeup clean "" 2 2 1 0 $a 0 1 $a
	done
	# waitid without WEXITED, another thread of Q takes the child
	def=NOWEXITED
	check tree violated 'without WEXITED' 1 0 6 0 1 1
	def=
}

mutants()
{
	check nowake violated 'no child to wait for' 1 0 3 1 2 0
	check orphan violated 'its original parent has not exited' 3 2 2 0 1 0
	check noreparent violated 'its parent has not exited' 0 0 1 0 3 3
	check fork violated "on its parent's ps_children" 0 0 4 0 3 1
	check attach violated "$orphan" 0 0 5 0 3 1
	check half violated "$orphan" 3 2 2 1 1 0
	check never violated 'SA_NOCLDWAIT is obeyed' 3 3 0 1 1 0
	check detach violated 'ps_opptr only while traced' 0 0 7 0 3 1
}

probes()
{
	def=PROBE
	for a in 1 2 3 4; do
		check patch violated "$acted" 0 0 1 0 $a 3
		check patch violated "$acted" 0 2 1 0 $a 2
		check patch violated "$acted" 0 2 2 0 $a 1
		for e in 4 8; do
			check patch violated "$acted|probe: forked" 0 0 $e 0 $a 1
		done
		for e in 5 6 7; do
			check patch violated "$acted|probe: ptraced" 0 0 $e 0 $a 1
		done
	done
	for a in 1 2; do
		check patch violated "$all" 1 2 2 0 $a 0
		check patch violated "$all" 2 2 1 0 1 0 0 $a
		for c in 0 1; do check patch violated "$all" 1 0 3 $c $a 0; done
		for e in 4 5 6 7 8; do
			check patch violated "$all" 1 0 $e 0 $a 1
		done
	done
	check patch violated "$all" 4 0 1 0 1 0
	for e in 1 2; do for a in 1 2; do
		check nozombie violated "$acted" 3 2 $e 1 $a 0
	done; done
	check all violated "$all" 2 2 1 1 1 0
	def=
}

# matrix <kernel>
matrix()
{
	for a in 1 2 3 4 5 6; do
		check $1 clean "" 0 0 1 0 $a 3
		check $1 clean "" 0 2 1 0 $a 2
		check $1 clean "" 0 2 2 0 $a 1
		for e in 4 5 6 7 8; do check $1 clean "" 0 0 $e 0 $a 1; done
		for e in 4 5 7; do
			check $1 clean "" 0 2 $e 0 $a 1
			check $1 clean "" 0 1 $e 0 $a 3
		done
	done
	# <ACTN> <ACTLATE>
	for x in "1 0" "2 0" "3 0" "4 0" "5 0" "1 1" "2 1" "3 1" "4 1"; do
		a=${x% *} l=${x#* }
		check $1 clean "" 1 2 2 0 $a 0 $l
		check $1 clean "" 1 0 3 0 $a 0 $l
		for e in 4 5 6 7 8; do check $1 clean "" 1 0 $e 0 $a 1 $l; done
		[ $l = 1 ] && rr=$a || rr="1 2 3 4 5 6 99"
		for r in $rr; do
			check $1 clean "" 4 0 1 0 $a 0 $l $r
			# the lost wakeup, in known
			case "$a $l $r" in "2 0 1"|"2 1 2") continue;; esac
			check $1 clean "" 2 2 1 0 $a 0 $l $r
		done
	done
	for x in "1 0" "2 0" "3 0" "4 0" "5 0" "6 0" "7 0" \
	    "1 1" "2 1" "3 1" "4 1" "5 1"; do
		check $1 clean "" 1 0 3 1 ${x% *} 0 ${x#* }
	done
}
patch_() { matrix patch; }
narrow() { matrix narrow; }
mvs2() { matrix mvs2; }
all() { matrix all; zombies all; }

# zombies <kernel>: pr is left to a tracer with SA_NOCLDWAIT, as nozombie.diff
# does; who waits gets it
zombies()
{
	for a in 1 2 3; do
		for r in 1 2 3 99; do
			check $1 clean "" 2 2 1 1 $a 0 0 $r
			check $1 clean "" 2 2 1 3 $a 0 0 $r
		done
		check $1 clean "" 2 2 1 1 $a 0 1 $a
		check $1 clean "" 1 2 2 1 $a 0
		check $1 clean "" 1 2 2 1 $a 0 1
		check $1 clean "" 0 2 1 1 $a 2
		check $1 clean "" 0 2 2 1 $a 1
	done
}

# exit1 <kernel> <NOCLD with SCEN TRACED>...
exit1()
{
	x=$1
	shift
	for def in "" LATEQ; do
		for s in 0 3; do for c in 0 1 2 3; do
			check $x clean "" 3 $s 0 $c 1 0
			for a in 1 2; do
				check $x clean "" 3 $s 1 $c $a 0
				check $x clean "" 3 $s 2 $c $a 0
			done
		done; done
		for c; do
			check $x clean "" 3 2 0 $c 1 0
			for a in 1 2; do
				check $x clean "" 3 2 1 $c $a 0
				check $x clean "" 3 2 2 $c $a 0
			done
		done
	done
	def=
}
exit_()
{
	exit1 tree 0 2		# 1 and 3: known
	exit1 nozombie 0 1 2 3
}

def=
for part in ${@:-known mutants probes exit patch narrow mvs2 all}; do
	case $part in
	patch|exit) ${part}_;;
	known|mutants|probes|narrow|mvs2|all) $part;;
	*) echo "unknown part $part"; exit 2;;
	esac
done
wait
cat "$tmp"/*.res
[ $(cat "$tmp"/*.res | grep -c "^ok ") -eq $n ]
