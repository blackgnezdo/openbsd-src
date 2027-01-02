# M1: msgsnd with IPC_NOWAIT and no memory

Build, run and report. Don't change the diffs, don't post anywhere, and don't
touch checkouts other than the worktree made below.

## What is being tested

`nowait.diff` (by mvs, on sysv_msg.c r1.58): msgsnd(2) with `IPC_NOWAIT` must
return `EAGAIN` when there is no memory for the message. Without the diff it
sleeps in `pool_get` or `m_get` until there is some. The proof of the diff is in
`regress/sys/cbmc/sysv/msg_nowait`.

The program, `msgnowait`, has three modes:

| mode | what it does |
|---|---|
| basic | every size from 0 to 2048, with and without `IPC_NOWAIT`, and the data is compared; full queue, bad type, bad address, removed queue |
| starve | sets `kern.maxclusters` to 1, fills sockets until no mbuf is left, then sends; restores the value, which wakes all who wait for an mbuf |
| race | 8 senders, 4 receivers and `IPC_RMID` on four queues |

starve and race also count how many messages the system takes before and after:
fewer after means that an error path leaked `num_msgs`.

The pool of `struct msg` can't be emptied this way, because the system allows
only 40 messages. Kernel MI covers that path: `inject.diff` makes one in eight
of the allocations with `IPC_NOWAIT` fail.

## Kernels

| name | tree | config |
|---|---|---|
| R0 | base, from batch R1 | KASAN_SYZKALLER |
| MN | base + nowait.diff | KASAN_SYZKALLER |
| MI | MN + inject.diff | KASAN_SYZKALLER |
| GN | as MN | GENERIC.MP |

The base is the syzbot-kasan commit 7d268c5ff58, which has sysv_msg.c r1.58.

## Steps

As in batch R2, with the changes you needed there for your machines:

    R=$HOME/s/kasan-triage/.work/src
    U=https://github.com/blackgnezdo/openbsd-src
    git -C $R fetch $U claude/cool-edison-p1l23i && TOOLS=$(git -C $R rev-parse FETCH_HEAD)
    BASE=7d268c5ff58ba29047049ffa4bf3ddae5b042a87
    W=$HOME/upck/wt-msg
    git -C $R worktree add --detach $W $BASE
    P=$HOME/upck/msgnowait
    mkdir -p $P && git -C $R archive $TOOLS regress/sys/cbmc/sysv/msg_nowait | tar -C $P -xf -
    K=$P/regress/sys/cbmc/sysv/msg_nowait

    cd $W
    patch -p0 < $K/nowait.diff && git commit -qam 'M1: nowait' && MN=$(git rev-parse HEAD)
    patch -p0 < $K/vm/inject.diff && git commit -qam 'M1: and injection' && MI=$(git rev-parse HEAD)

On a reject, stop and report it. Then, in the same shell, back in the directory
that holds upc/:

    cp -R $K/vm/tests/. upc/tests/      # new files only
    upc/tests/buildk.sh MN $MN KASAN_SYZKALLER
    upc/tests/buildk.sh MI $MI KASAN_SYZKALLER
    upc/tests/buildk.sh GN $MN GENERIC.MP
    upc/tests/batch-M1.sh

If R0 is gone, build it from $BASE. The steps are separate boots; run them in
parallel if the machine has room for it.

## Expected results

| step | expect |
|---|---|
| starve-R0 | `M1CHK basic OK`; `M1CHK starve BUG`, "msgsnd with IPC_NOWAIT sleeps, size, sent (20, n)". Or size 300 or 2000, if 20 still fits |
| all-MN, all-GN | `OK` for all modes; in starve, "Resource temporarily unavailable" for the three sizes and "blocking msgsnd sleeps" |
| all-MI | `OK` for all modes, with more EAGAIN in race |
| regress-R0, regress-MN | the same results |

How to read them:

- **BUG, a panic, KASAN or a hang on MN, MI or GN** is the most important
  result. Report it with the whole log.
- **starve-R0 with `OK`** contradicts the reading of the code. Report it; the
  clean runs of starve then mean little.
- **starve SKIP** means that the mbufs did not run out. It is never a pass.
  Report the INFO lines; "still going" means the children need more than two
  minutes, "ran out of mbufs for n of 3 sizes" that free mbufs were left.
- **vmstat -m** is printed before and after: compare mbufpl, mcl2k and
  sysvmsgpl InUse. Sockets and the system itself use mbufs as well, so only
  growth in the hundreds means something.
- **Witness.** Compare any reversal with the R1 logs of R0.

While starve runs, nothing in the guest can get an mbuf, so network daemons stop
for up to a few minutes. Don't run it on a machine you need.

The program runs on OpenBSD and, for basic and race, on Linux. If it needs a
fix, make it, rerun the affected steps and list the change.

## Report

Push the `M1-*` logs and `summary-M1.txt` as with R2. Then give:

1. A table of step, expected, seen. Say "not run" where that is the case.
2. The INFO lines of starve for R0 and MN.
3. Any BUG, KASAN or witness report on MN, MI or GN.
4. Any change you made to the program, suite or batch.

## Results

Run on 2027-01-01, logs in `upc/logs/M1-*` at c1d376fa3 (branch
claude/upc-kasan-tests). All steps ran and gave the expected result. There is no
panic, KASAN or witness report.

| step | seen |
|---|---|
| starve-R0 | basic OK; starve BUG: "msgsnd with IPC_NOWAIT sleeps, size, sent (20, 0)" |
| all-MN | basic, starve, race OK |
| all-MI | basic, starve, race OK |
| all-GN | basic, starve, race OK |
| regress-R0, regress-MN | sysvmsg, sysvsem, sysvshm, mbuf, unixsockets pass on both |

In starve, MN, MI and GN return EAGAIN for 20, 300 and 2000 bytes, and msgsnd
without IPC_NOWAIT sleeps. Race, 300 seconds each:

| kernel | sent | EAGAIN | queues removed |
|---|---|---|---|
| MN | 16149834 | 3101269 | 8892 |
| MI | 17902900 | 5732784 | 9980 |
| GN | 51041761 | 9893426 | 10046 |

After it sysvmsgpl has 0 items in use, and mbufpl and mcl2k have no more than
before. MI was built from inject.diff without an include of dev/rndvar.h, a file
that does not exist; the diff here has that fixed.
