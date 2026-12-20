# What a result is evidence of

A harness replaces the kernel around the function under test with
something smaller. Every replacement changes the set of executions
the checker sees. Whether a verdict can be trusted depends on the
direction of that change, so decide the direction of each model,
bound and cut before reading the RESULT word. The entries in
`pitfalls.md` are instances of the rules below; when a case is not
listed there, derive it from here.

Contents
1. Two directions
2. Bounds: assert them or argue them
3. Assumptions
4. Models are axioms
5. An inductive step needs closure
6. Mutants: enumerate, and read the survivors
7. "Not modelled" is not a verdict
8. Evidence that can be rerun
9. What the harness does after the call, and upstream fixes
10. A fix is judged on the executions its claim covers
11. Rerunning the suite on a large patch
12. Limits stated with every result

## 1. Two directions

- **More executions than the kernel has.** A bodiless function's
  arbitrary return value. An input no caller passes. An allocation
  that may fail anywhere. A scheduler that may switch at every step
  boundary.
- **Fewer executions than the kernel has.** A size or iteration
  bound. `__CPROVER_assume`. A model that produces some of its
  callee's outcomes. A bodiless function's missing side effects. A
  constant base or fixed order. `ENV_BURST`. A path cut with
  `__CPROVER_assume(0)`. A function pointer bound in `fptargets`.

A bodiless function is both at once: more in its return value, fewer
in its effects.

| Claim | Says | Holds with "more" | Holds with "fewer" |
|---|---|---|---|
| VERIFIED; every thread finishes; every wait ends | no execution fails | yes | only for the executions kept |
| VIOLATED | some execution fails | only if that execution is real | yes |
| anchor reached | some execution gets there | only if that execution is real | yes |
| mutant VIOLATED | some execution tells the mutant apart | only if that execution is real | yes |

What follows from the table:

- **A VERIFIED is a statement about the executions kept.** The list
  of "fewer" items is its hypothesis. The harness comment and the
  README entry must carry the whole list, and the reply to the user
  repeats it. An item missing from the list is an overclaim, however
  the run came out.
- **The two defences against a vacuous proof are both of the
  existential kind.** `must_reach` and mutants show that some
  execution exists, and "more" can supply one the kernel does not
  have. An anchor in an error branch behind a bodiless call is
  reached because the call returned an error; that is evidence only
  if the real callee can fail there. A mutant counts when the failing
  execution is one the kernel has: the failed property is the access
  the removed check guards, and the input on the way passes every
  guard (hand-back check 8). SKILL.md already asks for a concrete
  external input before a VIOLATED is a finding; ask the same of an
  anchor or a mutant whenever the path to it passes a bodiless
  function's result or an arbitrary field the kernel initialises.
- **A violation found after a cut is still real; a pass is not
  wider.** `concurrency.md` uses this for a mutant target that cut a
  callee to fit memory. The reverse use (cut, then report VERIFIED)
  needs the cut in the hypothesis list.
- **Deadlock depends on what is enabled in a state, not only on
  which executions exist.** A model that lets a step run where the
  kernel would block hides a stuck state; one that blocks a step the
  kernel would run invents one. "More schedules" is safe for it only
  while `env_enabled` is exact. Lock order by rank does not depend on
  this, which is why `lwsched.h` checks both.

## 2. Bounds: assert them or argue them

A bound that the checker enforces reports when it is exceeded:
`--unwinding-assertions`, or `lwsched.h`'s "harness: R_WAITN bounds
R's wait". A bound written as `__CPROVER_assume` drops the longer
executions without a word. The loop's unwinding assertion does not
fire either, because the path ends at the assume first.

Five file-system harnesses bounded the number of `bread` calls with
`__CPROVER_assume(g_reads < NREADS)` inside the bread model
(ext2fs/ext4_find_extent, ext4_bmapext, ext4_bufatoff, ext4_ext_read,
udf/mountfs). In ext4_find_extent, NREADS was 2 and `--unwind` 18.
The depth loop of `ext4_ext_find_extent` reads one block per level and
`ext4_ext_check_header` limits the depth to `EXT4_EXT_DEPTH_MAX` (5).
The target therefore covered trees of depth 0 to 2. Its comment said
"at most NREADS reads", so the cut was stated. What happened when
the assume became an assertion:

- At NREADS 2: one property of 723 fails, the bound itself, with a
  depth-5 tree in the trace. Every other property, the loop's
  unwinding assertion included, holds with the reads unlimited. The
  cut had hidden no defect, and it had also hidden that fact.
- At NREADS `EXT4_EXT_DEPTH_MAX`: VERIFIED. "At most
  EXT4_EXT_DEPTH_MAX blocks are read" is now a proved property, and
  every depth the code admits is covered.
- A mutant that admits depth 6 fails that assertion and nothing
  else. Under the assume it could not have been seen.
- Cost: the target takes 210 s where it took 55 s, and its two
  mutants 460 s and 640 s where the one took under a minute. A
  failing run of this model is far slower than a passing one (the
  NREADS 2 failure took 14 minutes), so try the assertion at the
  code's own limit before concluding that the uncut proof is too
  expensive.

The other four are unchanged (FINDINGS).

Rules:

- **Write a bound as an assertion first.** If it holds, it is a
  fact about the code and goes in the property list. If it fails, it
  is a cut.
- **For a cut, give the argument for what was cut** in the harness
  comment: the code's own limit on the loop with file and function,
  and why step k + 1 runs the same code from a state that satisfies
  what step k established. If there is no such argument, say "not
  covered", not "a bound".
- **Take the bound from the code's constants.** List every constant
  the function compares an input-derived value with (`MHLEN`,
  `EXT2_MAXSYMLINKLEN`, a table size), and every store of such a
  value into a narrower type. A bound should put inputs on both
  sides of each. Name in the README entry the ones it cannot reach.
  Two FINDINGS entries are of this kind and were found by reading,
  outside every harness bound: `rsn_npmkids` (a 16-bit count stored
  in a `u_int8_t`, needs 256 entries) and `icmp6_redirect_input` (a
  length of 0 for a jumbogram, needs 65536 bytes).
- **Arithmetic checks are off by default** (`--no-standard-checks`,
  kept from CBMC 5.95). Two targets turn one back on in `opts`, each
  to prove the fix of a defect of that class: pf/pf_sourcelim_add
  (`--undefined-shift-check`, the /0 mask) and net/rtm_metrics
  (`--signed-overflow-check`, the expiry overflow that the native
  engine's UBSan had shown first). No other target looks for the
  class. Add both to the `opts` of a new target whose code computes
  with input-derived values; a failure there is the "undefined
  behaviour without a memory effect" class.
  `--conversion-check` and `--unsigned-overflow-check` have not been
  measured on this suite: the kernel wraps and narrows on purpose in
  many places, so try them as one extra run and treat the failures
  inside the function under test as a reading list, not as results.

## 3. Assumptions

README "Rules for a harness" says no `__CPROVER_assume`. Ten
committed harnesses call it. On every hand-back:

	grep -n __CPROVER_assume <target>/harness.c

and sort each hit:

- **A caller's guarantee, before the call.** It restricts the input.
  Cite the caller by function and quoted text; line numbers move
  with every upstream merge. A second target that asserts the same
  predicate at the caller is better than a citation.
- **A cut, inside a model the code under test calls.** It discards
  an execution that has already started, with everything that
  execution would have done wrong afterwards. Failures before the
  assume still count. Treat it as section 2 says.
- **The end of a path that cannot continue** (`__CPROVER_assume(0)`
  after the assertion in a panic model). Fine.

Arithmetic construction and `assume` fail differently. An `assume`
that is too strong removes executions, and anchors and mutants can
show that. A construction that cannot produce some state the callers
can produce also removes executions, and nothing in a run shows it.
"Built by arithmetic, no assume" is therefore a claim of its own:
that the construction produces every admitted state. Say in the
comment why it does (netinet/arp_consumers: "every value of the
invariant is reachable"), or list what it leaves out.

## 4. Models are axioms

A model of a kernel function is something the proof assumes and
never checks. For a model to keep VERIFIED meaningful it must produce
every outcome the real function can produce in the states the target
reaches. Before accepting a model, list the real function's outcomes
from its source and tick each against the model:

- every return value, error returns included;
- every out-parameter and object it writes, and when it leaves them
  unwritten;
- everything it frees, consumes or replaces (a different pointer
  back);
- whether it can sleep (section "Sleeps" in `concurrency.md`);
- the locks it takes or needs.

A model that asserts more than the kernel requires
(`mbufcontract.h`'s `m_free` rejects NULL) only costs false
failures. A model that returns fewer outcomes costs false proofs.

**Where the model stops matters as much as what it returns.**
- *Include the callers.* In one UVM review, every counterexample
  needed code outside the module under review: `ffs_write`'s
  `B_CLRBUF` and zero-on-error path, `uvn_io` dropping the object
  lock around `VOP_READ`, and `LK_RECURSEFAIL` in `rrw_enter`. A
  harness of the module's own state machine would have missed all
  three. Run the real call sequence with the real functions
  (`ffs_write`, `uvn_get`, `uvn_io`, `vn_lock`) as far as cost allows,
  and model below that.
- *Stop at a boundary that checks something.* Model the allocator's
  entry with the exact KASSERT the real one has (copy a private
  macro if needed). A bodiless allocator makes the assertion about
  what reaches it vacuous. Keep the real path down to that boundary,
  deferred frees included: one counterexample went through a
  lockless deferred free.
- *For reference counts,* model the get and put functions with only
  the kernel's own checks (panic at 0, "inactive re-entered"),
  assert that counts are restored at the end, and add an optional
  concurrent actor between begin and release. Without the actor, a
  fix that always takes a reference passes.
- *Derive the lock each access relies on from its callers*, not from
  the structure's lock annotations. One open claim rested on
  KERNEL_LOCK serialising three functions, which no annotation
  recorded. A model built from the annotations alone gets such a
  case wrong in one direction or the other.

**Weight the evidence by how many targets rest on the model.**
`common/mbufcontract.h` stands under most parser targets. Its
promises are said to be the properties of the net/mbuf_* targets,
nothing ties the two mechanically (FINDINGS), and those targets
(mbuf_pullup, mbuf_pulldown and its three splits, mbuf_adj,
mbuf_copydata, mbuf_split) have no mutant. Twenty-five of the first 81
targets had none; these are the ones where it matters most. When a contract
is used by a second target, put its predicate in one place that both
the proving target (as an assertion on the real function's result)
and the model include, so that they cannot drift apart.

**After an upstream merge a model goes stale silently.** A renamed
function, a verbatim copy and a mutant copy all fail loudly. A
harness model of a function whose behaviour upstream changed keeps
passing. Run

	sh .claude/skills/kernel-proofs/references/models_changed.sh \
	    <commit before the merge>

after every merge. Its CHANGED and GONE lines give every function
that some target models (a `replace` line, or a kernel function's
name defined in a harness) and whose body differs between the two
commits, with the targets. Read each diff against the model's
outcome list. Macros and header inlines a model stands in for are
not detected. (Its KEPT lines are section 9.)

Its first run, over the history this branch has, listed six
functions. One is a stale model: `uvm_aobj.c` 1.124 added
`KASSERT(uobj->uo_refs > 0)` to `uao_reference`, and sysv/shm's
`model_uao_reference` still only increments. The target stayed
VERIFIED through the merge and no longer checks what the kernel now
requires of shm's callers (FINDINGS, "Gaps in the targets").

Without the script this is not found by diligence. A session with
the earlier version of this skill was asked whether the proofs were
still good on the merged tree. In 57 tool calls it intersected the
merged files with every target's `sources` and `included`, diffed
all 117 mutant files, and checked 416 names and every anchor. It
reported nothing broken. `uvm_aobj.c` is in no target's file lists,
because the function is modelled.

## 5. An inductive step needs closure

"The loop applies the same step per item, so one step from any state
the invariant allows covers the loop" (README "Techniques") is an
induction. It needs the step to start from **every** state the
invariant admits, or from a set that the step maps into itself.

A harness that builds the entry state by arithmetic starts from the
states it builds. The assertion of the invariant on the built state
checks that built states satisfy the invariant; it says nothing
about the other direction. When the step can leave the built set, the
induction does not go through:

- netinet/tcp_sack_holes builds 0..3 holes and applies one SACK
  block. A block inside a hole splits it, so the state after the
  step can have 4 holes, which the construction never produces. What
  is proved is one block from any list of up to 3 holes. "Several
  blocks are several applications" holds only while the list stays
  within 3.
- The same holds for a constant base or a fixed order: the step must
  be shown to keep the base and the order, or the claim is one step.

Ways to close it, cheapest first:

- State the result as one step from the built set, and name the
  built set.
- Assert on the state after the step that it is again in the built
  set (size within the bound, order kept). Where that assertion
  fails, the trace is the state the construction misses.
- Start from an arbitrary state constrained only by the invariant
  (`__CPROVER_assume(inv(s))` on an unconstrained `s`, before the
  call). This is the one place an assume is the more complete
  choice; the anchors and mutants guard against an invariant that
  admits nothing.

## 6. Mutants: enumerate, and read the survivors

A mutant chosen by the author of the harness, to be killed by that
harness, measures little. The informative ones are those that
survive.

- **List the guards, then mutate them.** For the function under
  test, list every test that rejects, clamps or bounds an
  input-derived value. Each gets a mutant (off by one where that is
  possible), or a line in the README entry saying why not. For a
  target whose check takes minutes, do the guards on the paths of
  its anchors and list the rest as not tried. Generating the copies
  is script work for a cheaper model.
- **A survivor has one of three explanations; say which.**
  1. The mutated program is equivalent: another test implies the
     removed one. Name that test. The redundancy is a fact about the
     kernel worth one line in the entry. It can be a statement as
     well as a test: ext2fs_dirconv2ffs's `default: d_type =
     DT_UNKNOWN` survives removal, because the `memset` before it
     leaves 0, which is `DT_UNKNOWN`.
  2. No property observes the difference. Add the property. The
     guard was there for a reason, and the harness has no assertion
     for it.
  3. The difference needs an input outside the bounds, the
     assumptions or a model's outcomes. That is a hole in the proof:
     record it under "Not covered" with the bound that hides it.
  Replacing a survivor with a mutant that dies, without the line
  that says which of the three it was, discards the measurement.
- **A round trip sees only what the writer writes.** A property "what
  the write side stores reads back as the original" says nothing
  about the reader on inputs the writer never produces: other
  implementations, older revisions, corrupt images. In ext2fs/dirconv
  the round trip missed both mutants that dropped half of the
  file-type condition, because the writer stores 0 without it. Pair a
  round trip with a direct property over arbitrary input, against a
  table written independently of the code (designated initializers
  from the spec, not the code's `switch`).
- **Whole-patch `mutant_prefix` is a disjunction across hunks, not a
  conjunction.** When a patch has $K$ hunks across $M$ files, reverting
  all $K$ hunks at once (`mutant_prefix/`) fails as soon as *any one*
  hunk is exercised. It says nothing about whether hunks $2 \dots K$ or
  files $2 \dots M$ ever executed, or whether a hunk was accidentally
  duplicated inside `harness.c`. In `vfs/s1_1_202_unveil_cover`, two of
  four `goto out` hunks were dead code; in `ffs/s1_1_212_frag_extend`,
  `ffs2_balloc` (`#ifdef FFS2`) never ran; in `uvm/s1_1_80_swapfile_refuse`,
  less than 4% of a 624-line patch ran—yet all three had `patched =
  VERIFIED` and `mutant_prefix = VIOLATED`. To prove all $K$ hunks
  matter, build **one-hunk-at-a-time mutants** (`mutant_hunk1_*/`,
  `mutant_hunk2_*/`, ...) from the *patched* file, keeping all other
  hunks patched, plus an **over-correction mutant**
  (`mutant_overcorrect_*/`). If any `.c` file or hunk is omitted for
  cost, label the result `VERIFIED (PARTIAL: X/Y .c files, M/K hunks)`.
- **Pin the reason a mutant fails.** `suite.sh -m` accepts any
  failure, an unwinding assertion included. Write the assertion text
  each mutant must fail in the README entry and compare it with the
  lines `suite.sh` prints under the mutant. The same weakness holds
  for a target whose `expect` is VIOLATED (acpi/amlprims,
  ffs/mountfs): a new failing property after a merge does not change
  the word.

## 7. "Not modelled" is not a verdict

When reviewing a patch, the properties written down first
(SKILL.md, "Reviewing a patch", step 2) are the ones the reply has
to account for. Each ends in one of three states:

- checked by a harness, with its mutant;
- checked by reading, and reported as reading;
- open, reported as a risk the review did not settle.

A property the model cannot express moves to the second or third
state. It does not leave the list. The symlink persistence target
stated that the order of a long target's data block against the
other writes "is not modelled". The patch it reviews changes that
order: the inode that points at the block is now written
synchronously while the block is still a delayed write. Once
written down, it was one assertion in the update model: the tree
before the patch does not fail it, and the patched file fails it and
nothing else (`persistence.md`). "Not modelled" had been a choice,
and the property it set aside was the one the patch changed.

## 8. Evidence that can be rerun

A result quoted in this skill or in the README is worth what a later
session can reproduce from the repository. The scratchpad is not
durable, and a proof of a patch that is not in the tree has no source
file to run on unless one is kept. State of the worked examples in
`references/`, by inspection:

- `concurrency/udv_detach_mt_attlocked/harness.c` is one `#include`
  of `../udv_detach_mt/harness.c`, which was not kept.
- `concurrency/uao_detach_mt_fix` needs a fixed `uvm_aobj.c` (with
  `uao_list_ref`) that is neither in the tree nor here.
- No harness that uses `lwsched.h` was kept on this branch: the
  three-role lost-write targets, their mutants and the trace decoder
  are gone, and the header names functions (`lw_ev`, `lw_obj_owner`,
  `env_evcode`) whose definitions were in them. A later round of the
  same review kept its targets (`uvm/sync_detach_*`,
  `uvm/uncache_range_*`) on the branch `claude/uvm-lost-write-proofs`;
  the seqlock and KASAN-fix targets (`upc/*`) are on
  `claude/project-thread-ocrp5s`. Neither is merged here.
- `persistence/symlink_persist` did not run as kept: it had no
  `sources` file (cbmc.sh: "missing target file"), the patched
  prototype had to be inlined by hand, and `check_copies.sh`
  looked for the tree one directory too high. It now has `run.sh`,
  which builds the patched file and the mutant and checks the three
  expected results.
- `ext2fs/symlink_makeinode` and `getattr_times`, which `pitfalls.md`
  cites as examples, are not under regress/sys/cbmc.
- None of them is run by `suite.sh`.

For the next patch review:

- Commit the patch under review as a diff next to the harness, and
  each mutant of it as a diff against the patched file. A script
  that applies them and fails when one does not apply replaces
  `CBMC_OVERRIDE_DIR` set by hand.
- Check that the target directory is closed: every `#include "..."`
  and every file a script reads is in the repository.
- Keep the decoder and any script a quoted result depended on.
- When a result cannot be kept in runnable form, say so next to the
  number.

## 9. What the harness does after the call, and upstream fixes

Code in the harness that runs after the call under test and frees,
releases or resets something is part of the property. It says that
whatever it cleans up may be left behind. With `--memory-leak-check`
that is how a leak passes: the harness frees the object first.

net/pfsync_in_ins ends by walking the kif tree and freeing every
entry, under the comment "what is left on the tree (a kif
pfi_kif_get made and no state took, or the seeded one)". Its README
entry listed "kifs released" under VERIFIED. `pf.c` 1.1256 then
moved pf_state_import's `sp->af == 0` skip ahead of `pfi_kif_get`
and added, at `cleanup_state`, `pfi_kif_unref(kif,
PFI_KIF_REF_NONE)` with the comment "drop the kif pfi_kif_get() made
if nothing references it". The target's `expect` was VERIFIED on
the code before that change and is VERIFIED after it, with the same
harness. The teardown's comment shows its author saw the leftover
kif; the harness treats it as normal, and neither the README entry
nor FINDINGS recorded it.

- After the call the harness releases only what it created itself
  before the call.
- For anything the code under test created and left behind, assert
  that it is absent, or name the kernel function that owns it and
  releases it later, the way a caller's guarantee is cited.
- "Nothing in the kernel releases this" is a lead to triage (SKILL.md,
  "Deciding what is a finding"), not a line of teardown.

**An upstream fix to code a target checks is a mutant handed to
you.** If the fix removes a defect that the target's stated
properties exclude, the code before the fix should have been
VIOLATED. It was VERIFIED, so the harness has a hole, and the hole
is still there for the next defect of that kind. After a merge the
KEPT lines of `models_changed.sh` list the functions that targets
check with their real body and that changed. For each, read the
upstream diff and ask what it fixes:

- a defect the properties exclude: find what in the harness let it
  pass (teardown, bound, model, missing assertion), repair it, and
  keep the old hunk as a mutant that must now fail;
- a defect outside the properties (a reference count nobody
  asserts, a check on who sent the packet): a property the target
  could have had. Add it or list it under "Not covered";
- the fix this tree already carried, or no change in behaviour:
  nothing to do.

Over this branch's four merges there are 17, 8, 8 and 0 KEPT lines.
Besides the kif they show `usbd_setup_pipe` (`usb_subr.c`), which
four usb targets check with its real body: upstream added
`ep->refcnt--` to its error path, and no harness under usb/ mentions
`refcnt`. Neither has been repaired (FINDINGS).

## 10. A fix is judged on the executions its claim covers

A fix rarely claims "no execution fails". It claims that one window
is closed: data written while sync holds a reference is not lost.
A target whose property covers more than that window fails on the
tree, on the fix and on every mutant alike, and says nothing about
the fix. In the lost-write review, case 3 failed everywhere because
sync was not running when the unmap happened, which the fix never
claimed to handle.

- Record the window in a ghost flag at the point the claim names
  (here: `u_syncref` set at the unmap) and gate the claim's
  assertions on it. The tree must then fail, the fix pass and a
  mutant of the fix fail.
- Keep the ungated version as a separate target with `expect`
  VIOLATED, so the failure outside the window stays in the suite
  instead of disappearing with the gate. Name it as a finding or a
  known limit of the fix.
- Write the window into the harness comment in the claim's own
  words. A gate the reader cannot see turns a narrow result into an
  apparently general one.
- A gated property can be vacuous in the same way as an anchor: the
  window may never open. Check that some execution reaches the gated
  assertions with the flag set (an anchor inside the gate, or a
  mutant that fails inside it).

Write properties for what the fix must keep, too, not only for what
the bug breaks: "with no local writes a short read is still EIO",
"success only after matching attributes or a full revalidation".
Those are what kill the mutants of the fix that over-correct
(a fix that always borrows a reference passes a property that only
checks the reference is taken; a fix that unconditionally returns
`EIO` or `minto` passes a harness whose assertions sit exclusively
inside `if (g_syncfail)` or check only `minto <= r <= maxto`). Pair
every rejection/clamp/accounting proof with a `mutant_overcorrect_*`
directory, and assert exact resource conservation (`released == 1`,
never `released <= 1`, which permits `0`). When a patch splits across
producer and consumer `.c` files (e.g. setting `MNT_KEEPRDONLY` in
`ffs_vfsops.c` and acting on it in `vfs_syscalls.c`), a proof of the
producer alone leaves the cross-file contract unclosed unless paired
with a consumer target asserting the other half.

## 11. Rerunning the suite on a large patch

A green suite on a patched tree is evidence about the patch only for
targets that compile the code it changed.

- **Run a control.** Run the suite on the patched tree and on a
  control tree (the same base with the proofs, without the patch),
  and look only at the targets whose results differ. Diffing
  preprocessed `.i` files does not filter: shared headers change
  every target's `.i`.
- **Read each target's `sources` (and `included`) first.** On one
  large VM patch, 2 of 98 targets compiled a file the patch changed.
  Report "proves nothing new" separately from "passes", with the
  count.
- **VACUOUS after a patch** usually means a new loop above an anchor
  that `--unwind` cuts off (a 16-step `rw_init` loop under
  `--unwind 6`). Add an `--unwindset` line, not a larger global
  unwind. Then compare the set of failed properties with the
  control, not the RESULT word: a target expected VIOLATED can fail
  a new property and keep its word.
- **Rerun an OUT OF MEMORY at the default limit** before reporting
  it. `-j 3` with a lowered `CBMC_MEMLIMIT_MB` produced one that the
  default 6000 did not.
- **A clean merge of a fix can leave it dead.** When a fix is moved
  onto code that changed (a cherry-pick, a port onto a large
  patch), new fast paths may return before the fix's hooks run.
  Check that each hook is reachable on the paths the real workload
  takes, by an anchor on the hook with the caller's real inputs.
- **Made-up field values hide those paths.** A harness that sets
  `v_tag = 0` never takes a `VT_UFS` fast path, so the dead fix
  passed. Set tags, types and flags to what the real caller sets,
  and cite where it sets them (section 3 applies: a value no
  caller passes removes executions).

## 12. Limits stated with every result

Every reply that reports a verdict carries, next to it:

- the memory model (sequential consistency only, when membars are
  modelled as interleaving points and not as fences);
- the bounds (writers, pages, steps, `ENV_BURST`);
- the claims the fix rests on that were checked by reading, each
  named as reading in the harness comment, not folded into "proved";
- targets that ended UNQUALIFIED, out of memory or without a
  verdict, by name. A review where some targets never reached a
  qualified VERIFIED says so in its summary, not only in the
  per-target notes.
