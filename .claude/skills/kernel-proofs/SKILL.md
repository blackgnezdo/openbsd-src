---
name: kernel-proofs
description: Drive bounded-model-checking proofs and proof-backed fixes of OpenBSD kernel code with the harness in regress/sys/cbmc (CBMC plus a native ASan/libFuzzer engine), delegating target construction to cheaper subagents. Use this skill whenever the user asks to prove, verify, model-check, harden or bug-hunt kernel code in this tree, to add or repair a target under regress/sys/cbmc, to turn a finding into a fix with a proof, to run or triage the proof suite, or to scale proof work with subagents — even if they only say "pick more targets", "keep going" or "practice more with proofs".
---

# Kernel proofs with cheaper subagents

You are the orchestrator. Cheaper models build targets; you pick the
targets, write the briefs, verify what comes back, fix the shared
framework when it is the obstacle, and decide what is a finding. The
mechanics of a target (file formats, harness rules, recipes) live in
`regress/sys/cbmc/README`. Read it once in full before your first
round; subagents read only the sections their brief names.

The goal the user set for this work: maximize future bug-fixing
velocity with provers, using many cheap models on a strong checker.
That makes the framework and the README the product, and each target
a test of them. When a subagent struggles, the valuable output is the
change that stops the next subagent struggling the same way.

## What a result is evidence of

Every model, bound and cut in a harness changes the set of executions
the checker sees, in one of two directions. Decide the direction of
each before reading a RESULT word.

- **More executions than the kernel has**: a bodiless function's
  arbitrary return value, an input no caller passes, a scheduler that
  may switch anywhere. VERIFIED survives these. VIOLATED, "anchor
  reached" and "mutant VIOLATED" do not, unless the execution behind
  them is one the kernel has.
- **Fewer executions**: a size bound, `__CPROVER_assume`, a model
  that produces some of its callee's outcomes, a bodiless function's
  missing effects, a fixed order, a cut path. VIOLATED survives
  these. VERIFIED holds only for the executions kept, and the list of
  what was dropped is part of the result.

The checks in "Verifying a hand-back" and the entries in
`references/pitfalls.md` are instances of this rule. For a case they
do not list, reason from the rule. `references/soundness.md` works it
out for bounds, assumptions, models, inductive steps, mutants, patch
reviews and harness teardown, with the cases from this tree. Read it before your
first round and before any reply that reports a result.

## The loop

1. **Pick targets** (you). See "Picking targets".
2. **Check the brief against the tree** (you). Grep every function
   name, signature and struct member you are about to put in a brief.
   Briefs written from memory have named functions that do not exist.
3. **Delegate** one target per subagent, in parallel, with the brief
   template in `references/brief-template.md`. Three to five subagents
   at once on a 4-core machine; each runs one checker job at a time.
4. **Verify the hand-back yourself** before believing or committing
   anything. See "Verifying a hand-back".
5. **Fold the lessons back**: every "README gap" a subagent reports is
   either a README edit, a framework change, or a note in
   `references/pitfalls.md` saying why it is neither.
6. **Commit** (you, never the subagent): kernel fixes as their own
   commits, target directories separately, shared-framework changes
   only after `sh selftest/run.sh` and `sh suite.sh -m` pass. A
   target is committed in a form that reruns from the repository
   alone: for a patch that is not in the tree, the patch and each
   mutant as diffs next to the harness (`soundness.md` 8). Each of
   the three patch reviews so far left results in this skill whose
   harnesses are not all in the repository.
7. **Record** in `regress/sys/cbmc/FINDINGS` what stays open after
   the round: unfixed findings, observations made by reading, and
   gaps in a target. A finding fixed in the same round, with its
   `mutant_prefix/` committed, gets no entry; the target's README
   entry describes it.

## Which model for what

From the delegations in this tree so far:

| Work | Model | Why |
|---|---|---|
| A target that follows an existing worked example (flat-buffer parser, attach/detach, validator-then-consumer) | Haiku | Succeeds when the brief names the example and the README sections |
| A target that needs a design choice (where to split, what the caller guarantees), finding-to-fix with mutants, scripting | Sonnet | Handles specified multi-step work and stateful targets |
| A new technique, a change to `common/`, `cbmc.sh`, `native.sh`, a cost problem nobody has solved yet | You | Cheaper models stall when the obstacle is in shared models or solver cost; they shrink the problem until it passes instead |
| A small validator on an ioctl buffer or flat struct (`net/bpe_add_addr`) | Haiku | Finished in one pass with a worked example |
| Producer/consumer and lookup targets built on an existing one (`net/rtm_output_cached`, `netinet/arp_consumers`, `netinet6/nd6_consumers`, `netinet6/nd6_proxy`) | Sonnet | All four finished, including a full packet parser path; each found a caller guarantee or cost trick worth recording |
| A read-only sweep for the same pattern in sibling code | Haiku (Explore) | Cheap and broad, but about half of its claims were wrong in detail (a family check it said was missing was in `nd6_lookup`); treat it as a candidate list |
| History of a check, other BSDs, userland callers | Sonnet with the git mirror | Found the commit that explained a check we had misread (see "Before changing a check") |
| The first model of a new kernel facility (the route table in `netinet/arp_proxy`) | You | Then hand later targets the worked example |
| Reviewing a whole patch or series under proof: property list, method choice, harnesses, mutants, verdict (UVM refcounts under concurrency; a nine-patch ext2fs series plus a KASAN patch) | Your own model, as a general-purpose subagent | Each took 1-1.5 hours and 100-200 tool calls; both found a defect, and both reported framework gaps |
| One small patch per target, tree VIOLATED and patch VERIFIED, with mutants of the patch | Sonnet; Haiku when the target is a copy of an existing one with counting models | Four finished in 1 to 2.3 hours and 85 to 240 tool calls each; one stalled on cost (a header dispatch under the track memcpy model, pitfalls 3) and finished after you narrowed the call |
| A patch review split by claim family (the write-path claims; the sync/detach claims) | Your own model or Sonnet, one subagent per family, in parallel | Two finished in about 100 and 200 minutes, 160 and 169 tool calls; ask each for counterexamples decoded to source lines |
| Porting the suite onto a large patch: which targets compile changed files, which results differ from a control run (`soundness.md` 11) | Sonnet | Mechanical triage worked; spot-check its claims about the code against the source before relaying them |
| A new kind of property on a patch (deadlock and liveness of a lost-write fix in uvm_vnode.c: three threads, three roles, three trees, five mutants) | Your own model, as a general-purpose subagent, run in the background | 6.3 hours and 383 tool calls; it built a new scheduler (`lwsched.h`) and a reachability script, and found two issues by reading |

A stalled cheap subagent is not a reason to relaunch it with a longer
budget. Read its notes, find which rung of the cost ladder it is on
(README "When a run exhausts time or memory"), fix that yourself, add
the fix to the README, then hand the target back.

## Picking targets

Good targets, in the order they have paid off here:

- A function that walks untrusted bytes in a loop: option, tag and TLV
  parsers, table validators, on-disk structure readers. Four of the
  five most recent ones produced a defect or a UB cleanup.
- A two-pass shape (validate, then act on the validated data). The
  second pass trusts the first; check that it can.
- Error paths that hand ownership back and forth (`m = NULL; goto
  done`). The leak check finds these cheaply.
- Attach/detach and ioctl dispatch with a small callee surface.
- On-disk structure readers in file systems (udf, ext2/ext4): every
  length, count and offset from the image. Mounting needs root, and
  the user has chosen to fix these in public.
- A patch that moves work ahead of a later failure point: the error
  path now runs with state it never saw before (ext2fs_makeinode's
  `bad:` and a written symlink block).

Poor targets: large state machines, code dominated by function
pointers. Concurrency is possible but costly: reference counts and
lock protocols over one object, by explicit interleaving
(`references/concurrency.md`). Many concurrent symptoms (KASAN reports
in particular) are sequential protocol violations: try a sequential
harness with a nondeterministic "another thread did X" first. Deadlock, lock order and bounded
liveness need blocking environment threads (`lwsched.h`, same file).

- A patch that moves, drops or adds a dirty mark, or reorders a write
  against the step that makes the object reachable. Model the update
  function with a ghost copy of what it writes, and assert ordering
  and persistence (`references/persistence.md`).

- A policy that decides from global counters when to give up, whom
  to throttle or whom to kill (an allocation retry loop under memory
  exhaustion). Copy it into a standalone model, let the environment
  choose every counter on every read, and prove "fails within N",
  with two actors for who is chosen (`references/policy.md`).

- An invariant over a shared object that one function establishes
  and others rely on (the route gateway behind an ARP or ND entry).
  Prove it in three kinds of target: the producer, after every path
  that can set up the object, including those that return before
  checking (`netinet/arp_rtrequest`); the consumers, assuming it
  (`netinet/arp_consumers`); and lookups that might hand a consumer
  an object outside it (`netinet/arp_proxy`). Each half found
  something the other could not: the producer target found two
  missing cases, the lookup target an unprotected proxy loop, the
  consumer target a caller guarantee (`nd6_resolve` relies on
  Ethernet's six-byte addresses).
- After a fix, the same pattern in sibling code: a read-only sweep,
  then each candidate checked by you before it becomes a target.
- Correctness, not only memory safety, for data-structure code: state
  the invariant a function keeps and a reference result, build an
  entry state that satisfies it by arithmetic, assert both after the
  call (README "Techniques": invariant preservation, conservation).
  One step from a built state covers a loop only if the construction
  reaches every state the invariant admits, or the step stays inside
  what it builds (`soundness.md` 5).
  The four TCP targets (reass, SACK list, SACK holes, urgent byte)
  came back VERIFIED with mutants that only such properties catch,
  settled three FINDINGS items, and found two degenerate-input
  behaviours (empty SACK block, empty hole) that bounds checks never
  would.

Prefer a function whose callers' guarantees you can state in two
lines. If you cannot, split: one target for the caller that proves the
guarantee, one for the callee that assumes it
(`netinet6/ip6_hopopts_input` with `netinet6/ip6_hopopts`).

## Verifying a hand-back

A subagent's report is a claim. Before committing, do these yourself;
they take a few minutes and each has caught a wrong report. They
apply unchanged to a hand-back from your own model: the lost-write
review came from one, and its targets were never committed.

1. `sh suite.sh -m <target>` and `sh native.sh <target>`. Compare with
   the report.
2. Read `must_reach`. Anchors must sit inside the cases that matter,
   not at the function's entry. A VERIFIED with weak anchors is the
   vacuous proof this framework exists to prevent.
3. Read the `NOBODY` line. A function with no body returns an
   arbitrary value and has **no side effects**: it does not write its
   out-parameters, free what it owns, or consume an mbuf. Any name
   there that fills a buffer or takes ownership needs a model, or the
   proof silently skips the writes and the leak check lies.
4. Diff the bounds against the brief. Subagents reduce packet sizes,
   segment counts and option counts until the run passes, and say so
   only in passing. A smaller bound is acceptable when stated in the
   harness comment and the README entry, and when the defect class
   you care about fits inside it. Compare the bound with the
   constants the function tests its input against and with the width
   of every type an input-derived value is stored in: the entry names
   each one the bound cannot reach (`soundness.md` 2).
5. Read every model the harness adds. A model that replaces `bcopy`
   by a range check is sound only if nothing later reads the copied
   bytes; a model that returns NULL to cut a path removes that path
   from the proof. Check that native builds do real work in such
   models (`#ifdef NATIVE_SHIM_H`), otherwise ASan sees nothing.
   For each model, open the real function and list its outcomes:
   return values with the error ones, what it writes and when it
   does not, what it frees or replaces, whether it can sleep. The
   model must produce each, or the comment names the ones it leaves
   out (`soundness.md` 4).
6. Check each assumption in the harness comment against the callers'
   source. An assumption stronger than what callers guarantee gives a
   false VERIFIED.
7. A mutant must exist and be VIOLATED for the reason intended, on a
   mutant built from the current kernel source. One mutant chosen to
   fail measures little: ask for the list of the function's guards
   with a mutant or a reason for each, and the assertion text each
   must fail (`soundness.md` 6).
8. Check every concrete input in the report against each guard on its
   path, with the struct sizes from a compile, or get it from
   `CBMC_TRACE=1`. Two reports in a row gave sizeof(struct
   sockaddr_dl) as 20 (it is 32) and inputs the code rejects; one gave
   an AF_LINK gateway of 7 bytes, which rtm_xaddrs never passes.
9. Check each restriction the harness places on its input against the
   caller that guarantees it, and cite file:line in the harness
   comment (RTM_RESOLVE clears RTF_CLONING, route.c; nd6_resolve's
   callers are Ethernet, if_ethersubr.c). A restriction no caller
   guarantees hides a path; one a caller does guarantee removes a
   false failure (the harness artifact in netinet/arp_rtrequest that
   took a trace to see).
10. Read the harness comment as a stranger would: it must stand
   alone. Remove references to "the brief" or "the report"; for an
   embargoed lead, nothing in it may hint at the lead.
11. A mutant that comes back UNQUALIFIED under `suite.sh -m` was not
   seen by any property. That has three possible causes, and the
   README entry says which: another kernel test implies the removed
   one (name it); no assertion observes the difference (add it, or
   record it: "SEQ_GT -> SEQ_GEQ not detected: changes only which of
   two equal entries survives"); or the difference needs an input
   outside the bounds, assumptions or models (a hole: list it under
   "Not covered"). A survivor swapped for a mutant that dies, without
   that line, is a measurement thrown away.
12. `grep -n __CPROVER_assume harness.c`. Each hit is a caller's
   guarantee before the call (cited), the end of a panic model, or a
   cut. A cut inside a model drops executions of the code under test
   without a message; it should have been tried as an assertion
   first (`soundness.md` 2 and 3). Ten committed harnesses call
   it although the README rule says none.
13. For each anchor and each mutant, look at what took the execution
   there. If it passes the arbitrary result of a bodiless function,
   or a field the kernel always initialises, the evidence holds only
   if the kernel can produce that value there.
14. Check that the directory is closed: every `#include "..."` and
   every file a script reads is in the repository.
15. Read what the harness does after the call. Anything it frees or
   releases that the code under test created is a leak the target
   cannot report. It needs the kernel function that releases it
   later, or it is a lead (`soundness.md` 9: net/pfsync_in_ins freed
   the leftover kif itself, and upstream later fixed the leak).

## Reviewing a patch someone else wrote

The user and peer sessions send patches to prove, often as text.
1. Save the text to scratch files, apply it to copies, and run the
   targets with `CBMC_OVERRIDE_DIR`. Diff it against any commits
   already on the branch first.
2. Write the properties down before any harness: the author's claims,
   plus what the change could break (callers' assumptions, error paths,
   lock order, new KASSERTs that callers must now satisfy, new reads
   of input the old code ignored, and behaviour the author did not
   describe: what a new limit drops besides the attack), and what
   the fix must keep doing (these kill the mutants of a fix that
   over-corrects). Take the scope from the callers: run the real
   caller sequence with the real functions where cost allows, and
   derive the lock each access relies on from the callers, not
   from annotations (`soundness.md` 4). Turn each lock annotation
   on the touched structures into an assertion. A new limit
   checked and then acted on outside a lock is a property too: read
   whether two callers can pass it at once (shared net lock). For a
   change to sleeping or locking code, add deadlock, lock order, lost
   wakeup and liveness. For a change to dirty marks or write order,
   add persistence and ordering. Give each property its own assertion
   text, so the tree and each mutant can be shown to fail the right
   one. Number the list: the reply accounts for every number.
3. Run every target on both the tree and the patched files. Report a
   defect the patch introduces separately from one already in the
   tree. A patch made against an older base: apply its hunks by hand
   to the current code and say where the result differs from the
   text sent. When the fix claims a window ("while sync holds a
   reference"), gate its assertions on a ghost flag for that window
   and keep the ungated target with `expect` VIOLATED
   (`soundness.md` 10). For a large patch under an existing suite,
   run a control tree and read each target's `sources` before
   counting passes (`soundness.md` 11). A VACUOUS result on the patched files usually means a
   `must_reach` anchor quotes a line the patch changed. Anchor on a
   fragment both versions keep (`dp, &dstd);`), not on the changed
   text.
4. For a defect, write the fix and show the same harness VIOLATED on
   the patch as sent and VERIFIED on the fix, with a mutant of the fix
   that is VIOLATED. Rerun that pair yourself before passing it on.
5. Separate what was proved from what was read in the reply, and
   state the bounds. Every property of step 2 ends in one of three
   states: checked by a harness with its mutant, checked by reading,
   or open. A property the model cannot express moves to reading or
   to open; "not modelled" in a harness comment does not close it
   (`soundness.md` 7). Give the limits of `soundness.md` 12 with
   every verdict. Replies to other sessions may have to go
   through the user as a file.
6. Keep the review rerunnable: commit the harness with the patch and
   its mutants as diffs, and any script a quoted number depended on.
   A harness that calls a changed interface does not build on the
   tree; keep it in scratch and commit it after the patch, not before.
7. For a cleanup whose claim is "same behaviour", prove equivalence
   of one loop step (`references/equivalence.md`). Rerunning the
   targets shows only that their properties still hold.

## Deciding what is a finding

Subagents report three different things as "kernel finding". Sort them
before acting.

- **Harness artifact.** The failing state cannot occur: an
  uninitialised global the harness never set up (`ip6counters`), a
  struct field left arbitrary that the kernel always initialises,
  hundreds of failures after a loop contract (a havocked state, not
  hundreds of bugs). Ask for the concrete external input (bytes on
  the wire, bytes on disk, ioctl arguments) that triggers it. No such
  input, no finding.
- **Undefined behaviour without a memory effect.** Pointer arithmetic
  that leaves the object before a bounds test, then a comparison
  (`rtm_xaddrs`, `ip6_process_hopopts`, `nd6_options`,
  `ieee80211_parse_rsn_body`). The user has accepted rewriting these
  as length comparisons, each as its own small commit with the
  pre-fix source kept as `mutant_prefix/`. The README section "When
  the only failures are pointer arithmetic" has the steps; name it in
  the brief of any parser target.
- **A defect with a memory or resource effect.** Confirm it three
  ways before calling it one: read the source and write down the
  input; see it fail under CBMC; see it under the native engine on
  the pre-fix source. Then stop and follow "Things only the user
  decides".

**Before changing a check you believe is dead or wrong**, find out
why it is there. List every entry to the code, including `goto`
labels; get its history from the public mirror (git over https works
through the proxy; cvsweb and GitHub web pages do not):

	git init --bare <scratch>/obsd.git
	git -C <scratch>/obsd.git fetch --filter=blob:none \
	    https://github.com/openbsd/src master
	git -C <scratch>/obsd.git log -L '/<text>/,+6:sys/net/rtsock.c'

and read the commit that added it. The family check in rtm_output
looked as if it could never fire; it fires on `goto change` from
RTM_ADD, the case its 2017 commit names. A "fix" that disabled it was
committed and had to be reverted (81bf8c4f0); net/rtm_output_cached
now pins the behaviour. A change that narrows or reverses a check goes
in as its own commit marked as a proposal, after the archaeology.

**Observations from the native engine alone** (UBSan signed overflow
in code the target passes through, such as rtm_setmetrics) are
findings to record in FINDINGS, not to fix inside the target. Bound
the harness's own nondet values (times, counters) so they do not
cause such reports.

A fix must be right for the kernel, not convenient for the harness.
One subagent chose the form of a fix so that a `must_reach` anchor
would still exist in the mutant. Review kernel diffs as kernel diffs.

## Things only the user decides

Resolve harness, model, cost and delegation problems yourself. Go to
the user for these, and only these:

- **Anything that looks exploitable by an untrusted party** (remote
  peer, unprivileged user, on-link host). The branch is on GitHub.
  Do not commit or push the fix, a `mutant_prefix/`, or text that
  describes the defect. Tell the user, offer a private patch with a
  description, and wait. After they have reported it, the failing
  target may be committed with a neutral message and `expect` set to
  its current result. Say what the setup needs: the ARP and ND
  gateway defects needed root to install a route, and a remote packet
  to trigger; the user judged those low enough to fix in public.
- **A fix that could reject input the kernel accepts today** (for
  example removing the early `break` in `rtm_xaddrs`).
- **Policy**: whether a reachable `panic()` on corrupt input counts
  as a finding; whether to draft larger validation code
  (`ffs_mountfs` geometry checks).
- **A change to a deliberate check**, after the archaeology above:
  propose it, with the history in the commit message.
- **Pull requests.** Never open one unasked.

A stop hook will ask you to commit whenever the tree is dirty. Do not
commit a running subagent's half-finished directory or an embargoed
fix to satisfy it; say why in one line and move on.

## Operating rules that keep rounds from being wasted

- **Subagents never edit shared files** (`cbmc.sh`, `native.sh`,
  `suite.sh`, `loopmap.py`, `common/`, `selftest/`, README, other
  targets, kernel sources in place). They report a diff. Several
  run at once, and one subagent's change to a shared model changed
  the results of two targets it never looked at.
- **Every real run goes through `cbmc.sh` with a budget file**
  (`CBMC_BUDGET_FILE`, `CBMC_BUDGET`). Subagents have overrun by
  copying the script and by calling `cbmc` directly. `CBMC_DRY=1` is
  free and catches configuration errors; require it after each edit.
- **After any change to `common/` or the scripts**, run
  `sh selftest/run.sh` and `sh suite.sh -m`. New models have turned
  two unrelated targets VACUOUS without anyone touching them.
- **The container restarts without warning** and kills subagents and
  background jobs. Briefs require a `NOTES` file in the scratch
  directory, appended after every run. After a restart, check
  `git status`, read the notes, and relaunch with "you are resuming;
  read NOTES first". Do not assume a silent subagent is alive.
- **Timings under load are 1.5 to 2 times the quiet ones.** Put a
  `timeout` file in a target whose check phase exceeds 150 s quiet.
- **You commit; subagents do not.** No model names in commits or
  files.
- **The tools may be missing** in a fresh container. The framework
  runs on CBMC 6.8.0 (Ubuntu 24.04 package from the diffblue/cbmc
  GitHub releases; dpkg -i, then `apt-get --fix-broken install` for
  bash-completion, or `dpkg -i --force-depends` if that fails) and, for the native engine, `libclang-rt-18-dev`.
  Installing needs the user's go-ahead; offer to put both in the
  environment's setup script so the next session has them.
- **Environment variables do not persist between tool calls.** A
  brief's `CBMC_BUDGET_FILE=... CBMC_BUDGET=...` must prefix every
  cbmc.sh command, or the runs go unlogged (one subagent lost six
  runs from its log this way).
- **The full `suite.sh -m` takes 3.5 to 4 hours with -j 1**
  (net/pfsync_input alone about 23 minutes). Use `-j 3` on this
  4-core, 15 GB machine (N times about 4 GB must fit). Run it in the
  background with `SUITE_LOGDIR` and stderr to a file: the report
  comes at the end, the "done <name> <result>" lines as jobs finish.
  After a restart, rerun only the targets with no "done" line
  (suite.sh takes target names).
- **Ask for a counterexample** with `CBMC_TRACE=1` rather than letting
  a subagent derive inputs by hand.
- **After merging upstream**, besides what fails loudly (pitfalls 6):
  `sh .claude/skills/kernel-proofs/references/models_changed.sh
  <commit before the merge>`. Its CHANGED lines are the kernel
  functions that targets model and that changed: such a target keeps
  passing on a stale model, so read each one against its model. Its
  KEPT lines are the changed functions that targets check with their
  real body: where upstream fixed a defect there, the target had
  passed on the defective code, so find the hole in the harness
  (`soundness.md` 9). Neither is found by rerunning the suite or by
  checking file lists, mutants and anchors.
- **Long runs and the tool's limits.** Foreground calls go to the
  background after about 2 minutes; background calls stop at 30
  minutes unless given a longer limit. A `suite.sh -m` on a target
  with a 10-minute check needs about an hour: give it an explicit
  limit (7200000 ms). A run killed from outside is logged as ERROR and
  counts against the budget; never wrap cbmc.sh in `timeout`.
- **Four subagents at once fit the machine** when no full suite is
  running; the four TCP targets used 6 to 25 of their 25 runs (the
  cheapest check took 10 s and used all 25 on size tuning). Give them
  25; the slowest took nearly four hours.

## When the checker runs out of time or memory

The README section of that name has the ladder and the measurements.
In brief, read the `PHASE` line and act on where the cost is:

1. Out of memory with `vars=0` right after a short symex: an object
   of symbolic size. Make it constant-size with the data at the end.
2. Symex dominated by library code: use contract models
   (`common/mbufcontract.h`) and prove the library separately.
3. Cost multiplies with a loop bound in the function under test: give
   the loop a contract (`loops` file), unless the loop body allocates
   or the invariant would have to describe data not yet visited; then
   use a small bound and say so.
4. Solver-bound with nothing above applying: split at an interface.
   A different SAT solver bought 1.3 to 1.6 times, no more; but that
   is enough to put a target under its limit: `--sat-solver cadical`
   finished tcp_reass (default solver timed out at 300 s) and
   tcp_dooptions (timed out at 1500 s), so try it before splitting.
5. Sequence-number or order-symbolic state (TCP lists): make the base
   a constant that puts the wrap inside the data, keep the list order
   fixed, reduce a per-item loop to one item from any invariant state,
   and list what that leaves out (README "Known limits").

6. Equivalence of two versions of a loop ran out of memory: prove
   that one step is equivalent instead (`references/equivalence.md`).

If none applies, that is new ground: work on it yourself, measure, and
write the result into the README before delegating again.

## Reference files

- `references/brief-template.md` — the brief to copy for each
  subagent, with the clauses that prevent known failure modes.
- `references/concurrency.md` — properties, method and pitfalls for
  concurrent code: safety with `uvmsched.h`, deadlock and liveness
  with `lwsched.h`, data loss with ghost versions, lock-free
  readers with a hook at every shared load, and when a sequential
  harness with a nondeterministic "other thread did X" is enough.
  `references/concurrency/` holds both schedulers, `anchors.sh`
  (reachability when location coverage is too slow) and two targets
  that do not build as kept (the file says what is missing).
- `references/policy.md` — bounded liveness and victim choice of a
  policy over global counters: a standalone model, the exact bound,
  two actors, every wait path, and the paired runtime test.
- `references/persistence.md` — what reaches the disk, and in what
  order: a ghost copy kept by the update model.
  `references/persistence/symlink_persist/` is the worked target.
- `references/equivalence.md` — proving that a cleanup keeps
  behaviour, one loop step at a time; `references/equivalence/
  readdir_step.c` is the worked proof.
- `references/soundness.md` — what each verdict is evidence of: the
  two directions, bounds, assumptions, models, inductive steps,
  mutants, patch reviews, rerunnable evidence.
  `references/models_changed.sh` lists stale-model candidates after
  a merge.
- `references/pitfalls.md` — symptom, cause and resolution for the
  problems met so far, grouped by where they show up. Read it when a
  hand-back looks wrong or a subagent stalls, before designing a new
  workaround.
- `regress/sys/cbmc/README` — target mechanics and recipes.
- `regress/sys/cbmc/FINDINGS` — open findings and observations.
