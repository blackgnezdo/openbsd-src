# plan-F: run the fork directory-reference experiments to a decision

`tests/plan-F.sh` chains F1b (already running), F1c (forced window) and
F1d (natural runs with the marker check). It stops as soon as the answer
is locked. Every decision goes to `logs/summary-F.txt` as a `DECISION`
line, followed by `PLAN-F DONE`.

## Before starting

1. Cherry-pick this commit and 120730137 (F1c). Both add new files only,
   except that 120730137 updates `tests/progs/forkmount.c`. F1b runs that
   start after the pick use the new forkmount: their INFO line shows
   `(stat S marker M)`, and plan-F reads both formats.
2. Build the F1c kernels AF0c, GF0c, AF1c and GF1c (RUNBOOK-F1c.md
   "Steps"). Without them, plan-F stops at stage 1 with "kernel not built".
3. Start `tests/plan-F.sh` in the background, the same way as other long
   batches. It waits for "F1b DONE" in summary-F1b.txt.

## Decision tree (also at the top of plan-F.sh)

| gate | condition | result |
|---|---|---|
| A | KASAN, panic or kernel-lock assertion in any F1b run | STOP: new finding |
| B | old order stale > 0 in F1b; new order clean on AF1b and GF1b | LOCKED: change holds (about 2 h from now, when F1b ends) |
| B | old order stale > 0; new order not clean | LOCKED: change fails |
| C | after F1c (about 1.5 h): new order stale > 0 | LOCKED: change fails |
| C | forced-window old order stale = 0 | STOP: forkmount can't see a stale cwd; needs a new test |
| C | old order stale seen by stat(".") (detection works, natural window rare); new order clean in F1b and F1c | LOCKED: change holds |
| D | old order stale seen only by the marker (stat(".") is blind): F1d reruns AF1b and GF1b with the marker check (about 45 min) | clean: LOCKED holds; else LOCKED fails |

Worst case is about 4.5 h from F1b's start, best case about 2 h.
"Clean" means both fd0 and fd32 runs present, ok > 0, stale = other =
parent_stale = 0, and no KASAN, panic or assertion.
