# reaper() against wait4(2): progs/reapstress.c.
#   RS_SECS (600), RS_PARENTS (4), RS_DETACH (4)
. /root/upc/lib.sh
: ${RS_SECS:=600} ${RS_PARENTS:=4} ${RS_DETACH:=4}
say "BEGIN reapstress secs=$RS_SECS parents=$RS_PARENTS detachers=$RS_DETACH"
info
ulimit -p $(ulimit -Hp)
mkdir -p $B
cc -O2 -Wall -pthread -o $B/reapstress $T/progs/reapstress.c ||
	{ fail "cc reapstress"; finish; exit 1; }
run reapstress reapstress $RS_SECS $RS_PARENTS $RS_DETACH
say "nprocs $(sysctl -n kern.nprocs)"
finish
