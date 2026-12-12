#!/bin/sh
# buildk.sh NAME COMMIT [CONF]: kernel from a commit in the kasan-triage repo
# into ~/upck/kern/NAME/{bsd,bsd.gdb}, with ddb unwrapped like bin/kasan.
set -e
name=$1 commit=$2 conf=${3:-KASAN}
R=$HOME/s/kasan-triage/.work/src
T=$HOME/upck/tree/$name
B=$HOME/upck/build/$name
rm -rf $T $B; mkdir -p $T $B $HOME/upck/kern/$name
git -C $R archive $commit sys | tar -C $T -xf -
printf 'include "arch/amd64/conf/%s"\noption DB_MAX_LINE=0\noption DB_MAX_WIDTH=0\n' $conf > $B/WRAP
config -s $T/sys -b $B $B/WRAP >/dev/null
cd $B && make -j8 > build.log 2>&1 || { tail -30 build.log; exit 1; }
cp -p bsd bsd.gdb $HOME/upck/kern/$name/
echo "$commit $conf" > $HOME/upck/kern/$name/COMMIT
echo "built $name"
