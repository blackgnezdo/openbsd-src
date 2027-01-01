# R2: exit1 with a tracer that is not the parent

Build, run and report. Don't change the diffs, don't post anywhere, and don't
touch checkouts other than the worktree made below.

## What is being tested

A process C is traced by T, which is not its parent; Q is the real parent. CBMC
found these in the unpatched kernel (`FINDINGS`, `kern/reap_env`), and none has
been seen on a real kernel yet:

| mode | what happens | bug |
|---|---|---|
| lost | T exits when C is already a zombie | Q stays asleep in wait4 |
| status | T has `SA_NOCLDWAIT` and exits while C is in exit1 | Q gets ECHILD, not the exit status |
| panic | T has `SA_NOCLDWAIT`, C exits | `KASSERT` in `process_reparent` |
| orphan | as panic, but Q has exited before; T exits right after C | `KASSERT(qr->ps_opptr == pr)` in exit1 |

`wakeup.diff` fixes lost, `nozombie.diff` the others. The program,
`tracerexit`, runs as nobody, so a panic also shows that no privilege is needed.
Its mode `race` mixes the first three with random delays, for the fixed kernels.

## Kernels

| name | tree | config |
|---|---|---|
| R0 | base, from batch R1 | KASAN_SYZKALLER |
| RN | base + wakeup.diff + nozombie.diff | KASAN_SYZKALLER |
| RA | RN + patch.diff + narrow.diff of `kern/reap_wait` | KASAN_SYZKALLER |
| GA | as RA | GENERIC.MP |

Both configs have DIAGNOSTIC, which the KASSERTs need. The base is the
syzbot-kasan commit 7d268c5ff58.

## Steps

As in batch R1, with the changes you needed there for your machines:

    R=$HOME/s/kasan-triage/.work/src
    U=https://github.com/blackgnezdo/openbsd-src
    git -C $R fetch $U claude/cool-edison-p1l23i && TOOLS=$(git -C $R rev-parse FETCH_HEAD)
    BASE=7d268c5ff58ba29047049ffa4bf3ddae5b042a87
    W=$HOME/upck/wt-tracer
    git -C $R worktree add --detach $W $BASE
    P=$HOME/upck/tracer
    mkdir -p $P && git -C $R archive $TOOLS regress/sys/cbmc/kern/reap_wait regress/sys/cbmc/kern/reap_env | tar -C $P -xf -
    K=$P/regress/sys/cbmc/kern

    cd $W
    patch -p0 < $K/reap_env/wakeup.diff && patch -p0 < $K/reap_env/nozombie.diff && git commit -qam 'R2: wakeup and nozombie' && RN=$(git rev-parse HEAD)
    patch -p0 < $K/reap_wait/patch.diff && patch -p0 < $K/reap_wait/narrow.diff && git commit -qam 'R2: and allproc_lock' && RA=$(git rev-parse HEAD)

Offsets of a few lines are expected. On a reject, stop and report it. Then, in
the same shell, back in the directory that holds upc/:

    cp -R $K/reap_env/vm/tests/. upc/tests/      # new files only
    upc/tests/buildk.sh RN $RN KASAN_SYZKALLER
    upc/tests/buildk.sh RA $RA KASAN_SYZKALLER
    upc/tests/buildk.sh GA $RA GENERIC.MP
    upc/tests/batch-R2.sh

The steps stress-RA and fuse-RA use the R1 suites `reapstress` and `reapfuse`,
which are in upc/tests already. If R0 is gone, build it from $BASE. Each R0 step
is a boot of its own, because a panic ends the run.

## Expected results

| step | expect |
|---|---|
| lost-R0 | `R2CHK lost BUG`, "Q not woken, C was a zombie" |
| status-R0 | `R2CHK status BUG`, "Q got ECHILD". The timing may also give the panic of panic-R0 |
| panic-R0 | `panic: kernel diagnostic assertion "child->ps_opptr == NULL || child->ps_opptr == child->ps_pptr" failed`, in `process_reparent` from `exit1`, in the first round |
| orphan-R0 | may panic with `"qr->ps_opptr == pr"`, or `R2CHK orphan OK`: T has to exit before the reaper gets to C |
| all-RN, all-RA, all-GA | `OK` for all five modes |
| regress-RA | as R1-regress-R0 |
| stress-RA | `PASS reapstress` |
| fuse-RA | `R1CHK slow OK`, `R1CHK wait OK` |

How to read them:

- **BUG or a panic on RN, RA or GA** is the most important result. Report it
  with the whole log.
- **panic-R0 without a panic**, or lost-R0 with `OK`, contradicts the model.
  Report it; the clean runs on the fixed kernels then mean little.
- **SKIP** means the program itself failed, for example in ptrace. It is never
  a pass. Report the INFO lines.
- **A hang on a fixed kernel** may be a lost wakeup: get ps and the locks from
  the HANG capture.
- **Witness.** Compare any reversal with the R1 logs of R0.

`tracerexit` passes all modes on Linux, and reports the two non-panic bugs when
they are simulated there. It has never been built on OpenBSD. If it needs a
fix, make it, rerun the affected steps and list the change.

## Report

Push the `R2-*` logs and `summary-R2.txt` as with R1. Then give:

1. A table of step, expected, seen. Say "not run" where that is the case.
2. The full panic message and trace from panic-R0, and from orphan-R0 if it
   panicked.
3. Any BUG, KASAN or witness report on RN, RA or GA.
4. Any change you made to the program, suite or batch.
