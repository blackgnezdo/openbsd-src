# Proving bounded liveness and victim choice of a policy

Learned on a VM out-of-memory livelock (the "O3" fix on top of the
UPC patch): a fault path that retried forever when memory and swap
were exhausted, and the fix that makes it fail with ENOMEM. The
method applies to any policy that decides from global counters when
to give up, whom to throttle, or whom to kill: allocation retry
loops, the pagedaemon's targets, rate limits, backoff.

## A small standalone model

The real code path is too large and its waits depend on other
threads, so the policy is checked apart from it.

- **Copy the policy function** into a standalone C file run with
  `timeout 60 cbmc --signed-overflow-check --unsigned-overflow-check
  --conversion-check file.c --function check_*` (pitfalls 6, "Code that
  is not in the tree"; standalone mathematical models in scratch are the
  one exception to `regress/sys/cbmc/`'s `cbmc.sh`-only rule). Keep the
  copy verbatim, and check it against the source after every change to
  either (`check_copies.sh` pattern).
- **The environment chooses every global the policy reads, on every
  read.** Each read of a counter (free pages, swap in use, the
  pagedaemon's progress) returns a fresh nondeterministic value. That
  is more executions than the kernel has, so a bound proved here
  holds for the kernel.
- **State the workload as assumptions** on those values: free memory
  never above the minimum, swap full, the pagedaemon keeps scanning.
  These remove executions; list them in the comment as the scenario
  the result is about.
- **Assert the outcome within a bound:** "ENOMEM within N calls". The
  tree fails it (reproducing the livelock); the fix passes.

It runs in seconds.

## Find the exact bound

Report "holds at N, fails at N-1" (41/40, 161/160 in the O3 work).
The failing run at N-1 shows the model is not vacuous, and the number
is what a runtime test can compare against.

## Read the policy as the code reads it

`MAX(x, atomic_load(...))` reads the global twice: the value kept can
differ from the value compared. With the environment choosing each
read, that gives counterexamples that are real for the macro but not
what a reader of the code expects. State safety properties over the
value the code actually decides on (assign it to a local in the
copy), or the counterexample is a false one for the property you
meant.

## One actor proves liveness; two are needed for fairness

The first fix proved bounded, then at runtime killed bystanders:
with equal budgets, the actor that has waited longest is chosen, and
that was not the one causing the shortage. A one-actor model cannot
express that. Model two or more competing actors (the cause and a
bystander) with their own state, and assert who receives the error
or is killed, not only that someone does.

## Enumerate every wait path before claiming a bound

A bound on one loop is a bound on that loop. The first fix bounded
the main fault retry; three fallback paths (`uvm_anwait`,
`pmap_populate`, `amap_populate`) waited with no limit. Grep every
sleep and retry reachable from the entry point and give each a line:
bounded by this model, bounded elsewhere (cite), or open.

## Pair the model with a runtime test

The counter model does not represent priority and pacing: who gets
the pages that reclaim frees, the refault bias, how fast swap fills.
Those effects were found only at runtime. For each model, write the
runtime test that exercises the same scenario, with the expected
numbers written down before it runs (the N from the model, which
process should die), and hand it to whoever has the machine as a
paste-ready message. Report the model and the runtime result side by
side; neither alone is the verdict.
