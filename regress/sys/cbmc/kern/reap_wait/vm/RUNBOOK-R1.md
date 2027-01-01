# R1: the reaper against wait4(2), under KASAN

Build, run and report. Don't change the two patches, don't post anywhere, and
don't touch checkouts other than the worktree made below.

## What is being tested

`reaper()` sets `PS_ZOMBIE` and then calls `knote_processexit(pr)`, which can
sleep and so release the kernel lock. The parent's wait4 can free `pr` there
while the reaper still uses it. Two patches, in `regress/sys/cbmc/kern/reap_wait`:

- `patch.diff` (by mvs) adds the rwlock `allproc_lock` around the reaper's work
  on a process and the `ps_children` walk in `dowait6()`. It should fix the use
  after free. It also holds the lock while `process_zap()` sleeps in `vrele()`,
  so other wait4 calls should block, and a FUSE daemon that calls wait4 in its
  release handler should deadlock.
- `narrow.diff`, on top, releases the lock in `process_zap()` before those
  sleeps. It should remove the blocking and the deadlock.

These are predictions from CBMC (`run.sh` in the same directory). R1 checks
them on real kernels.

## Why KASAN fits

`process_pool` and `proc_pool` have no per-CPU cache, so `pool_put()` poisons a
freed `struct process` at once, and the reaper's next access to it reports. The
report names the allocating and freeing stacks, which identifies the bug.

There is no quarantine. If a fork reuses the slot before the reaper touches it,
that hit is missed. So a clean run proves little without a run that fails on
the same load. `vm/window.diff` provides that: a test-only 2 ms sleep in the
reaper, where `knote_processexit()` can sleep, for processes named reapstress.
**Never land it.**

## Kernels

| name | tree | config |
|---|---|---|
| R0 | base | KASAN_SYZKALLER |
| RM | base + patch.diff | KASAN_SYZKALLER |
| RC | base + patch.diff + narrow.diff | KASAN_SYZKALLER |
| R0W, RMW, RCW | the same + window.diff | KASAN_SYZKALLER |
| GC | as RC | GENERIC.MP |

KASAN_SYZKALLER adds WITNESS, KQUEUE_DEBUG and VFSLCKDEBUG. The base is the
syzbot-kasan commit 7d268c5ff58. Its kern_exit.c is 1.256.

## Steps

Run this from the directory that holds the upc/ checkout:

    R=$HOME/s/kasan-triage/.work/src
    U=https://github.com/blackgnezdo/openbsd-src
    git -C $R fetch $U claude/cool-edison-p1l23i && TOOLS=$(git -C $R rev-parse FETCH_HEAD)
    git -C $R fetch $U syzbot-kasan
    BASE=7d268c5ff58ba29047049ffa4bf3ddae5b042a87
    W=$HOME/upck/wt-reap
    git -C $R worktree add --detach $W $BASE
    P=$HOME/upck/reap
    mkdir -p $P && git -C $R archive $TOOLS regress/sys/cbmc/kern/reap_wait | tar -C $P -xf -
    K=$P/regress/sys/cbmc/kern/reap_wait

    cd $W
    R0=$BASE
    patch -p1 < $K/vm/window.diff && git commit -qam 'R1: base + window (never land)' && R0W=$(git rev-parse HEAD)
    git checkout -q --detach $BASE
    patch -p0 < $K/patch.diff && git commit -qam 'R1: mvs allproc_lock' && RM=$(git rev-parse HEAD)
    patch -p0 < $K/narrow.diff && git commit -qam 'R1: release before the sleeps in process_zap' && RC=$(git rev-parse HEAD)
    patch -p1 < $K/vm/window.diff && git commit -qam 'R1: RC + window (never land)' && RCW=$(git rev-parse HEAD)
    git checkout -q --detach $RM
    patch -p1 < $K/vm/window.diff && git commit -qam 'R1: RM + window (never land)' && RMW=$(git rev-parse HEAD)

Offsets of a few lines are expected. On a reject, stop and report it. Then, in
the same shell, back in the directory that holds upc/:

    cp -R $K/vm/tests/. upc/tests/             # new files only
    for k in R0 RM RC R0W RMW RCW; do
        eval c=\$$k; upc/tests/buildk.sh $k $c KASAN_SYZKALLER || break
    done
    upc/tests/buildk.sh GC $RC GENERIC.MP
    upc/tests/batch-R1.sh

Run `batch-R1.sh win-R0W` alone first. If it gives no KASAN report, stop: the
test can't see the bug, and the other stress results would mean nothing.

The stress and FUSE steps add up to about 2.5 h if nothing stops early, plus
the two regress steps. `RS_WIN` and `RS_NAT` in the environment change the
stress lengths (default 300 and 1800 s).

## Expected results

| step | expect | what it shows |
|---|---|---|
| win-R0W | **KASAN use after free** of a `process` pool item, soon after the start | the test can see the bug |
| win-RMW | `PASS reapstress`, no KASAN | patch.diff fixes it |
| win-RCW | `PASS reapstress`, no KASAN | narrow.diff keeps the fix |
| fuse-R0 | `R1CHK slow OK`, `R1CHK wait OK` | today's behaviour |
| fuse-RC, fuse-GC | `R1CHK slow OK`, `R1CHK wait OK` | no blocking, no deadlock |
| fuse-RM (last) | `R1CHK slow BUG`, then no `wait` line and `UPCRUN HANG` | patch.diff alone blocks and deadlocks |
| regress-R0, regress-RC | the same results on both | nothing else broke |
| nat-RC, nat-GC | `PASS reapstress` | real timing, no forced sleep |
| nat-R0 | may report KASAN, may pass | whether the bug shows without help |

How to read them:

- **win-R0W's report.** The access should be in `reaper` or in something it
  calls (`knote_processexit`, `mtx_enter`), the free stack should go through
  `process_zap` from `dowait6`, and the allocation through fork. A different
  report is a separate finding.
- **reapstress.** `PASS` means no panic, every parent's forked and reaped counts
  are equal, and it ended. If it never ends, that may be a lost wakeup. Get
  ps and the locks from the HANG capture.
- **fuse-RM's hang.** In the captured `ps` and `show all locks`, expect
  fusewait and waitprobe waiting on `allproclk`, and that lock held by the shell
  that ran `prog`, itself asleep in `fuse`. Any other picture is not the
  predicted deadlock. upcrun stops the VM by itself.
- **SKIP** in an R1CHK line means the check didn't run. It is never a pass.
- **Witness.** Reversals don't stop the run. Any that names `allproclk` is a
  finding. Compare others with the R0 runs.
- A KASAN report on RM, RC, RMW or RCW is the most important result. Stop and
  report it.

If a program or suite needs a fix, make it, rerun the affected steps and list
the change.

Not part of this test: if a program's parent ignores SIGCHLD, the reaper itself
can wait for the FUSE daemon. By reading, neither patch changes that.

## Report

Push the `R1-*` logs and `summary-R1.txt` as with earlier batches. Then give:

1. A table of step, expected, seen. Say "not run" where that is the case.
2. The full KASAN report from win-R0W with its alloc and free stacks, and
   whether nat-R0 reported without the window.
3. From fuse-RM: the blocked time, and the ps and lock lines for the hang.
4. Every witness line, panic or difference in regress, quoted.
5. Anything changed or skipped, and why.

Clean up with `git -C $R worktree remove $W` only after the logs are pushed.

## Results

Run on 2026-12-31 (VM time), kernels on syzbot-kasan 7d268c5ff58. Logs: `upc/logs/R1-*` and
`summary-R1.txt`, branch `claude/upc-kasan-tests`, 1a6f94c12.

| step | seen |
|---|---|
| win-R0W | KASAN use after free, `processpl`: reaper, `knote_processexit`, `mtx_enter`; freed by `process_zap` from `dowait6` |
| nat-R0 | the same, within 20 s, no forced window |
| win-RMW, win-RCW | PASS, about 7600 and 8600 processes |
| nat-RC, nat-GC | PASS, 30 min, about 276000 and 3.2 million processes |
| fuse-R0, fuse-RC, fuse-GC | slow OK, wait OK |
| fuse-RM | slow BUG (10.3 s), then HANG: `sh` holds `allproclk` in `vrele` from `process_zap`, asleep in `fuse`; fusewait, waitprobe and the reaper wait for `allproclk` |
| regress-R0, regress-RC | PASS, the same on both |

No witness report. The first fuse-R0 and fuse-RC runs failed on the suite itself
(a function named `stop`, a missing include path); both are fixed here.
