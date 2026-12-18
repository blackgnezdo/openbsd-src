# VM batch S1 for upc-min series1 (instructions for the agent writing it)

Goal: runtime checks on an amd64 qemu/vmm guest for series1 patches whose
review says `vm: yes`, comparing two kernels:

- S0 = GENERIC.MP built from upstream 409832006bc (no series1)
- S1 = GENERIC.MP built from the tip of claude/project-thread-5ho3vv
  (409832006bc + series1)

Each check must print exactly one of these lines:

    S1CHK <id> OK <short detail>       the fixed behaviour
    S1CHK <id> BUG <short detail>      the behaviour the patch fixes
    S1CHK <id> SKIP <reason>           could not set up the check

Expected: BUG on S0, OK on S1. A check that cannot tell them apart is useless:
base each one on the exact failure in upc/min/review/<id>.md and the diff in
upc/min/series1/<id>-*.diff, and read the patched and unpatched kernel code
(`git show <commit>^:<path>`, commit from upc/min/status.tsv) to be sure the
check sees the difference.

## The test harness you are writing for

The worker runs suites with upcrun.py from the upc/tests directory of
branch claude/upc-kasan-tests. Read these with
`git show origin/claude/upc-kasan-tests:<path>`:
upc/tests/upcrun.py (header), upc/tests/suites/lib.sh,
upc/tests/suites/forkmount.sh, upc/tests/suites/nfs.sh,
upc/tests/batch-F1b.sh, upc/tests/buildk.sh, upc/forkdir/RUNBOOK-F1b.md.

Facts:
- A suite is a guest shell script in suites/, run as root from rc.firsttime;
  it sources /root/upc/lib.sh (say, fail, finish, info, buildprogs, run, mkfs1,
  mnt). The test disk is sd1 (fresh, `--disk MB`), optional sd2.
- buildprogs compiles every progs/*.c with `cc -O2 -Wall -pthread ... -lkvm`
  in the guest (OpenBSD, clang). Programs must be plain OpenBSD C.
- upcrun.py fails a run on panic/ddb/uvm_fault; a check that may panic the
  stock kernel must be its own suite step so one panic does not hide the
  rest.
- buildk.sh NAME COMMIT CONF builds a kernel from a commit in the worker's
  repo; use CONF GENERIC.MP (upstream has no KASAN config).

## What to write (all new files, under upc/min/vm/ in this tree)

- `tests/progs/s1_<id>.c` per check that needs C (prefix keeps them apart
  from the existing progs).
- `tests/suites/s1safe.sh`: all checks that cannot panic either kernel,
  in sequence; `tests/suites/s1p<id>.sh`: one suite per check that may
  panic S0. Each suite: `. /root/upc/lib.sh`, `say BEGIN ...`, info,
  buildprogs, the checks, finish. A BUG line must not call fail (so the S0
  run still completes); only harness problems call fail.
- `tests/batch-S1.sh`: like batch-F1b.sh, steps `safe-S0 safe-S1 p<id>-S0
  p<id>-S1 ...`, summary lines in logs/summary-S1.txt that include every
  S1CHK line (grep -ao 'S1CHK [^"]*' on the log).
- `RUNBOOK-S1.md`: why, kernels (exact buildk.sh lines, how to fetch the
  branch into the worker's repo), steps, expected results per id.
- `PASTE-S1-to-upc-worker.txt`: a short numbered message for the worker in
  the style of /mnt/project-files/fork-dirref-runtime/PASTE-F1b-to-upc-worker.txt
  (copy files from this branch into its upc/ checkout: list the exact paths).

## Checks to write (wave V1: deterministic ones)

Safe (no panic expected): 1.32, 1.31, 1.139, 1.88, 1.173, 1.141, 1.142,
1.150, 1.94, and the FFS write-error group 1.05, 1.11, 1.12, 1.207, 1.212,
1.214 using a vnd on a sparse file that lives on a small, nearly full FFS
(build that setup once as a shell function; check the vnd really returns
write errors before trusting the results), and the reload group 1.176,
1.208 (vnd images, mount -u -o reload).
May panic S0: 1.100 (madvise len 0 at the end of a mapping followed by a
hole) and 1.97 (kqueue EVFILT_READ on a file, umount -f, kevent).
NFS loopback (reuse nfs.sh's export setup): 1.25, 1.83, 1.84 in a suite
s1nfs.sh (safe unless the review says it panics; 1.84 is a double free on
S0, so give it its own suite).

If a check turns out to be impossible or unable to separate S0 from S1, drop
it and say why in RUNBOOK-S1.md. Do not edit sys/, status.tsv, review or
cbmc notes, and do not run git commands that change anything. You cannot run
the guest here; check C syntax where you can (e.g. `cc -fsyntax-only` will
not have OpenBSD headers, so just be careful) and `sh -n` every script.

When done, reply with the list of checks per suite and any you dropped.
