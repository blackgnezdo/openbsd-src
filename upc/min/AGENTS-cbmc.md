# CBMC pass for upc-min series1 (instructions for proof agents)

**Read first (since 2026-12-20): the kernel-proofs skill in
`.claude/skills/kernel-proofs/SKILL.md`** (task mode C, "Prove a fix or review
a patch", and sections 1, 3, 4, 6), plus `references/soundness.md` and
`references/pitfalls.md`. Where the skill and this file differ, the skill wins
on proof method (numbered property list first, the proof triangle with
mutants of the fixed code, "Not covered" lists, budgets, scratch NOTES); this
file wins on where results go (upc/min/cbmc/<id>.md, no edits to status.tsv,
no commits). Orchestrators brief subagents with
`.claude/skills/kernel-proofs/references/brief-template.md`.

Tree: /home/user/openbsd-src (branch claude/project-thread-5ho3vv): upstream
OpenBSD master with every series1 patch applied, one commit per patch.
Patch diffs: upc/min/series1/<id>-*.diff. Review note with the proposed
property: upc/min/review/<id>.md. Commit of a patch: the `commit` column of
upc/min/status.tsv; the pre-patch file is `git show <commit>^:<path>`.

The CBMC framework is regress/sys/cbmc. Read its README sections "Adding a
target", "Rules for a harness", "Reading the output" and "When a run
exhausts time or memory" before writing anything. cbmc 6.8.0 is installed.
Run cbmc.sh from regress/sys/cbmc with target paths relative to it.

For each patch id you are given:

1. Make a target regress/sys/cbmc/<area>/s1_<id with . replaced by _>_<short>
   (e.g. ffs/s1_1_206_inode_range), copying the closest existing target.
   The property is the one in the review note, unless reading the code shows
   a better one; it must be an assertion about kernel behaviour (no UAF, no
   out-of-bounds, error returned, state kept), not about the harness.
2. Patched tree: `sh cbmc.sh <target>` must give VERIFIED, with must_reach
   anchors on the fixed path (no VACUOUS).
3. Pre-patch: put the pre-patch version of each changed file in
   <target>/mutant_prefix/ (same file names) and run
   `CBMC_OVERRIDE_DIR=<target>/mutant_prefix CBMC_NO_COVER=1 sh cbmc.sh <target>`.
   It must be VIOLATED on the intended property (check the failed property
   names; use CBMC_TRACE=1 when unsure). If it fails for another reason,
   the harness is wrong.
4. If the patched tree is VIOLATED on the intended property, that is a
   finding against the patch: keep the target, record the trace, stop there.
5. Write upc/min/cbmc/<id>.md:

       id: <id>
       target: <path>
       patched: VERIFIED|VIOLATED|VACUOUS|TIMEOUT|OOM|gave-up  (<time>s)
       prepatch: VIOLATED|...  (<time>s) failed: <property names>
       property: <one sentence>
       model: <what is stubbed or assumed, bounds>
       not_covered: <what the model leaves out>
       finding: <only if the patch itself is wrong, else ->

Limits: run one cbmc at a time. Use CBMC_BUDGET_FILE=/tmp/cbmc-budget-<id>
CBMC_BUDGET=12 for each id; when the budget is exhausted write the note
with `gave-up` and the reason, and go to the next id. Keep
CBMC_MEMLIMIT_MB at its default and CBMC_TIMEOUT at most 900.

Do not edit anything under sys/, do not edit upc/min/status.tsv, and do not
run git commands that change anything (no add, commit, checkout, stash,
reset). Only create files under your own target directories and
upc/min/cbmc/.

When done, reply with one line per id:
`<id> patched=<..> prepatch=<..> target=<path>` and any finding.

## Tips learned by earlier agents

- The framework never defines FFS2, so `#ifdef FFS2` code in sys/ufs is not
  compiled. To cover UFS2, `#define FFS2 1` before #including the kernel .c
  file in the harness (ffs/s1_1_211_nodealloc_write).
- Take ufs headers only through the #included kernel file; including them
  again gives "redefinition of struct ext2fs_dinode".
- Make mutant_prefix files by `patch -R` of the series1 diff on the current
  file (delete the .orig).
- amd64 atomics are inline asm, which CBMC ignores: redefine
  atomic_setbits_int and friends as plain C in the harness, as
  common/procsched.h does (uvm/s1_1_174_flush_failed).
- Allocate objects with CBMC_NEW, not malloc or static arrays: 1.95 went
  from 7M variables (timeout) to 3 s.
- Reuse models from existing s1_* targets in the same area.
- nfs code under `#ifdef NFSSERVER`/`NFSCLIENT` is not compiled unless the
  harness defines them before #including nfs_socket.c or nfs_syscalls.c.
- Failed builds count against the budget: check with CBMC_DRY=1 first.
- Never wrap cbmc.sh in `timeout`; use CBMC_TIMEOUT.
- A kernel file #included from sys/dev/usb (via `included`) silently uses the original from -I sys/dev/usb: VACUOUS anchors, overrides ignored. Compile it as `sources` and list functions in `keep`.

## Readability follow-ups (Greg, 2026-12-19)

If the patch's new code could be made easier to read locally (a clearer
condition, a helper, a better name, a comment that says why), add a line
`readability: <idea>` to the note. It is a follow-up idea for later, not a
reason to hold the patch; write `readability: -` when there is none.
