---
name: kernel-proofs
description: Drive bounded-model-checking proofs, failure diagnoses, patch reviews, and proof-backed fixes of OpenBSD kernel code with the harness in regress/sys/cbmc (CBMC 6.8 plus a native ASan/UBSan/MSan/libFuzzer engine), either directly or by orchestrating cheaper subagents. Use this skill whenever the user asks to prove, verify, model-check, debug a failing/broken proof (VIOLATED/VACUOUS/TIMEOUT), review a patch, harden or bug-hunt kernel code in this tree, add or repair a target under regress/sys/cbmc, run or triage the proof suite, or scale proof work with subagents — even if they only say "why did this proof break", "pick more targets", "keep going", or "practice more with proofs".
---

# OpenBSD Kernel Proofs (`regress/sys/cbmc`)

This skill drives bounded model checking and sanitizer fuzzing of OpenBSD kernel code using `regress/sys/cbmc`.

Whether you are executing a proof task directly or orchestrating subagents, **the framework (`regress/sys/cbmc/`) and its `README` are long-lived engineering products**: every target tests them, and whenever an agent struggles, the durable fix is an improvement to the shared models, scripts, `README`, or `references/pitfalls.md` so the next agent does not hit the same wall.

---

## Start Here: Route by Task Mode (Read Only What You Need)

`regress/sys/cbmc/README` is ~1,940 lines: **lines 1–816** are the framework mechanics and recipes; **lines 817–end** are the per-target catalogue. **Do not read the entire 1,100-line target catalogue upfront**—read lines 1–816 when you need harness mechanics, and `grep` specific worked examples by name.

| Your task | Read first | Follow sections below |
|---|---|---|
| **A. Diagnose a failing or broken proof** (`VIOLATED`, `VACUOUS`, `TIMEOUT`, `OUT OF MEMORY`, `ERROR`) | The target's `harness.c`, `must_reach`, `opts`, `replace`, `mutant*/`, and the kernel function under test | **1** (Soundness), **2** (Diagnosing Failures), **3** (Critical Traps) |
| **B. Build or repair one target directly** | `regress/sys/cbmc/README` **lines 1–816** + all files in the 1–2 closest existing targets | **1**, **3**, **5** (Finding Triage), **6** (15-Point Verification) |
| **C. Prove a fix or review a patch** | `references/soundness.md` + the patch diff + callers of touched functions (+ `persistence.md`, `concurrency.md`, `policy.md`, or `equivalence.md` if applicable) | **1**, **3**, **4** (Patch & Fix Proofs), **5**, **6** |
| **D. Orchestrate parallel subagents** (multi-target round or patch series) | `regress/sys/cbmc/README` **lines 1–816** + `references/soundness.md` + `references/brief-template.md` | All sections, especially **5**, **6**, **7** (Subagent Loop & Hygiene) |

---

## 1. Core Soundness Law: What a Verdict Actually Proves

Every model, bound, assumption, and stub changes the set of executions CBMC explores in one of two directions. **Classify every harness choice before trusting any `RESULT:` word** (full derivations in `references/soundness.md`):

- **MORE executions than the kernel has** (over-approximation):
  - A bodiless function (`NOBODY`) returning an arbitrary value;
  - Inputs or struct field values no real caller ever passes;
  - `M_NOWAIT` / DMA / I/O failing at arbitrary points;
  - A scheduler that interleaves at every step boundary.
- **FEWER executions than the kernel has** (under-approximation):
  - Any size, packet-length, or `--unwind` / `--unwindset` bound;
  - Any `__CPROVER_assume(...)`;
  - A model producing only a subset of its real callee's outcomes or error codes;
  - A bodiless function (`NOBODY`) omitting real side effects (not writing out-parameters, not freeing/consuming buffers);
  - A constant sequence base, fixed list order, `ENV_BURST` cap, `fptargets` restriction, or arithmetic state builder that cannot construct every valid state.

*(Note: a bodiless function is **both at once**—MORE in its return value, FEWER in its missing side effects.)*

| Verdict / Observation | Meaning | Survives MORE executions? | Survives FEWER executions? |
|---|---|---|---|
| `RESULT: VERIFIED` | No explored execution fails | **Yes** | **Only for the kept executions** (every FEWER item is an unproved hypothesis) |
| `RESULT: VIOLATED` | Some explored execution fails | **Only if that execution is real in the kernel** | **Yes** (a failure after a cut is still real) |
| `must_reach` anchor hit | Some explored execution reaches line | **Only if that execution is real in the kernel** | **Yes** |
| Mutant `VIOLATED` | Some explored execution distinguishes mutant | **Only if that execution is real in the kernel** | **Yes** |

Four rules follow directly:
1. **List every FEWER item in `"Not covered"`**: Put the complete list in the `harness.c` top comment, the `README` entry, and your reply (`soundness.md` 1, 12). Omitting a restriction overclaims what `VERIFIED` proved.
2. **Audit existential evidence (`VIOLATED`, anchors, killed mutants) for impossible MORE values**: If the path to an anchor, mutant kill, or violation relies on a bodiless callee's return value or an arbitrary struct field the kernel always initializes, check with `CBMC_TRACE=1` that real kernel execution can produce that value.
3. **Write bounds as `__CPROVER_assert`, never `__CPROVER_assume`**: Putting `__CPROVER_assume(g_reads < N)` inside a model (`bread`, `pool_get`) silently discards longer runs and prevents loop unwinding assertions from firing (`soundness.md` 2). Assert the bound at the code's own limit first; if you must cut below it, document why step $k+1$ repeats step $k$ or list it under `"Not covered"`.
4. **Teardown frees ONLY what the harness created before the call**: Never free or unref objects left behind by the code under test after it returns—doing so hides real kernel leaks from `--memory-leak-check` (`net/pfsync_in_ins` hid a real `pfi_kif` leak this way; `soundness.md` 9). Assert leftover objects are absent, or cite the kernel function that owns and frees them later.

---

## 2. Diagnosing a Failing or Broken Proof

Run `cbmc.sh` and `suite.sh` from `regress/sys/cbmc/` (`cd regress/sys/cbmc && sh cbmc.sh <area>/<target>`; both scripts also accept an absolute path to a target directory in scratch when prototyping).

### 2.1 `RESULT: VIOLATED` — The 5-Step Trace-to-Root-Cause Chain

Do **not** guess counterexample inputs by reading the C code—hand-derived inputs repeatedly misstate struct sizes and guard interactions. Follow this exact chain:

1. **Pin the failing assertion and file:line**:
   Read the printed `FAILURE` line(s) above `PHASE check`. Verify whether the failure is in:
   - *Harness setup / precondition assertion* (fix the harness state construction first); or
   - *Kernel check (`KASSERT`, pointer/bounds/free/leak/unwinding) or harness postcondition*.
   *(If multiple assertions fail, `CBMC_TRACE=1` traces the **first** failure in `check.out`. Fix or isolate the first failure in a scratch copy if you need to trace a second one.)*
2. **Generate a concrete counterexample with `CBMC_TRACE=1`**:
   ```sh
   cd regress/sys/cbmc && CBMC_TRACE=1 CBMC_KEEP=1 sh cbmc.sh <target>
   ```
   *(Add `CBMC_NO_COVER=1` if the cover phase is slow or when tracing a mutant via `CBMC_OVERRIDE_DIR=<dir>`. Note: failed `--unwinding-assertions` cannot be traced—raise `--unwindset` on candidate loop IDs from `CBMC_DRY=1` or place an anchor inside the loop to identify which loop exceeded its bound.)*
3. **Read the trace—and know what `cbmc.sh`'s 60-line summary hides**:
   `cbmc.sh` prints up to 60 lines of `assignments:` from `main()` onward, **but its filter (`cbmc.sh:451`) strips out**:
   - Every assignment to `0`, `0u`, `0ul`, or `NULL` (e.g., `rc=0`, `error=0`, `ptr=NULL`);
   - Every `return_value_*` variable and `=&` address assignment;
   - Bytes written through a cast pointer (such as a `sockaddr` or `ata_log_page_10h` overlaid on a `uint8_t *` buffer);
   - Filenames (line numbers jump between `harness.c` and `#include`d kernel `.c` files).
   **Whenever a zero/NULL value, function return, pointer out-parameter (`*outp = ...`), or cast buffer is involved**: inspect `<workdir>/trace.out`. Keep two `trace.out` quirks in mind:
   - Only read the **first** `Trace for ...` block (`n == 1`); subsequent `Trace for` blocks are `no-body` coverage markers.
   - Inside that first block, CBMC 6 also emits intermediate `Violated property: ... no body for callee ...` markers at every bodiless call before reaching the **real** `Violated property:` at the very end of block 1, and `memcpy`/struct writes dump huge `{ .field = ... }` literals. Slice block 1 cleanly (including call arrows `↳`/`↵`, `=0`, `=NULL`, and `return_value_*`) with:
     ```sh
     awk '/^Trace for /{if(++n>1)exit} n==1 && / main\(\)$/{m=1} m && /^(↳|↵|Violated|  file |  [0-9]+: [^=]+=[^{])/ && !/__CPROVER|tmp_statement|malloc_value|goto_symex|\.\$pad/{sub(/ \([01 ]+\)$/,"");print}' <workdir>/trace.out | tail -120
     ```
   Read **upward** from the final `Violated property:` to find the exact call (`↳ file:line`), branch, and assignment that produced the bad value.
4. **Substitute the trace values into every C guard on the path**:
   Plug the concrete numbers from the trace into each `if` condition, mask, and array index in the kernel function and in `harness.c`. Take `sizeof(...)` and `offsetof(...)` from the trace or a compile, never from memory (`sizeof(struct sockaddr_dl)` is 32 on OpenBSD amd64, not 20).
5. **Check whether the defect is in the kernel/fix or in the harness**:
   Never assume one side is right without checking both:
   - **Check kernel invariants and reserved sentinel slots**: `grep` where the array, limit, or flag is allocated and initialized in `sys/`. Watch for off-by-one against reserved slots (e.g., an array of `N` entries where slot `N - 1` or `0` is reserved at attach/init time for error recovery or a sentinel, leaving only `0 .. N - 2` valid for normal commands, or an `N`-byte buffer reserving 1 byte for NUL).
   - **Diff against `mutant_prefix/` and `mutant_*/`**: If the target has mutant directories, `diff -u <target>/mutant_*/<file>.c ../../sys/.../<file>.c` immediately reveals the exact invariant and historical bug the target pins.
   - **Check for harness drift**: If `harness.c` copies lines from a caller (e.g., `caller_ncq_recovery`), copies helper functions (`check_copies.sh`), or probes a callee (`probe()`), check whether a kernel fix changed the caller/callee contract (such as switching from checking `*out_slot < 0` to checking a nonzero return value) while the harness copy kept the old convention.
   - **Check for an over-broad property window**: If a fix only closes a specific race/state window ("while sync holds a reference") and the harness asserts unconditionally, gate the assertion on a ghost flag for that window (`soundness.md` 10).

### 2.2 `RESULT: VACUOUS` — 6-Point Reachability Checklist

`cbmc.sh` checks `VACUOUS` **before** `VIOLATED`. Inspect every `UNREACHED: file:text` line:

1. **Anchor text changed, deleted, or on an uncoverable token**:
   - A patch or mutant modified/removed the anchored line (anchor only text preserved by both pre-patch, post-patch, and every mutant);
   - Anchor is on a `goto` label (`drop:`)—labels are never covered locations; anchor the first statement after the label;
   - Anchor is on line 2+ of a multi-line `if (...)` condition—CBMC records location coverage on the **first** line of the condition only.
2. **`sys/dev/usb/*.c` placed in `included` instead of `sources`**:
   `cbmc.sh` passes `-I$SYS/dev/usb` *before* `-I$W/included`. `#include "usb_subr.c"` therefore compiles the un-staged `$SYS/dev/usb/` file while `must_reach` checks `$W/included/`, breaking anchors (`VACUOUS`) and silently ignoring `CBMC_OVERRIDE_DIR`! **Always** put `sys/dev/usb/*.c` files in `sources` + `keep`, never `included`.
3. **Code compiled out by a missing `#ifdef`**:
   `cbmc.sh` defines `_KERNEL`, `__OpenBSD__`, `DIAGNOSTIC`, and `NBPFILTER 1`. Code under `#ifdef FFS2` (UFS2), `#ifdef NFSSERVER`, `#ifdef NFSCLIENT`, `#ifdef MULTIPROCESSOR`, `#ifdef INET6`, etc. vanishes silently unless `#define`d in `harness.c` before `#include` (or via `<target>/config` for config-generated headers like `pf.h NPF 1`, `dt.h NDT 0`). Inspect `$W/<file>.i` (`CBMC_KEEP=1`) when unsure.
4. **amd64 `atomic_*` inline asm silently did nothing**:
   See Trap 1 below—if a branch depends on a flag or counter updated by `atomic_setbits_int`, `atomic_inc_int`, `atomic_dec_int_nv`, or `atomic_cas_uint`, CBMC ignored the inline assembly and never changed the memory.
5. **Loop bound too small above the anchor**:
   A loop ahead of the anchor (or a shared model like `strlcpy`) exceeded `--unwind` / `--unwindset` and cut off the path. Check `$W/check.out` for unwinding failures and add `--unwindset LOOP_ID:N` (get `LOOP_ID` from `CBMC_DRY=1 sh cbmc.sh <target>`).
6. **Early memory error halted the path before the anchor**:
   In the cover run, an out-of-bounds write stops execution along that path. Run `CBMC_NO_COVER=1 sh cbmc.sh <target>` to inspect `FAILURE` lines directly (`suite.sh -m` already passes `CBMC_NO_COVER=1` for mutants).

### 2.3 `TIMEOUT` or `OUT OF MEMORY` — Cost Ladder (Read `PHASE` First)

Do **not** blindly raise `CBMC_TIMEOUT` (raising past ~15 minutes has never rescued a stuck formula) and do **not** raise `CBMC_MEMLIMIT_MB` before applying the ladder matched to the `PHASE` line:

1. **`status=oom` with `vars=0` after a few seconds of `symex`**:
   An object of symbolic size (`__CPROVER_allocate(n, ...)` with symbolic `n`) is accessed through a struct pointer. Allocate a **constant** buffer size and place the variable-length data at the **end** of the object so overruns still fault (`mc_seg` in `common/mbufcontract.h`: OOM -> 7 s).
2. **Small `symex` (<5 s), modest `vars` (<300k), yet solver times out**:
   64-bit symbolic division, modulo, or divider-multiplier checks (`uint64_t` `a / b`, `a % b`, or asserting `(a / b) * b <= a` as in rate-token math `SEC_TO_NSEC(sec) / limit`). `cbmc.sh`'s `HINT` misleadingly says *"neither loops nor allocation sizes explain it: split the target"*. Narrow the divisor/dividend bit-width (e.g., `0..255` via `nondet_uchar()` and list full width in `"Not covered"`), avoid bit-blasted 64-bit `UDIV * UMUL` postconditions (check bounds + concrete points instead), or try `--sat-solver cadical` (>300 s timeout -> 6 s on `pf_statelim_add`).
3. **Small `symex`, huge `vars` (>500k) or solver OOM**:
   - Untyped byte-array allocations from default `malloc`/`pool_get`: replace with typed `CBMC_NEW(type)` / `CBMC_NEW_ARRAY(type, n)` models (`sysv/shm`: 2.4M vars timeout -> seconds).
   - Byte writes through `u_char *` into an mbuf's `m_dat`/`m_pktdat` union: attach a constant-size `CBMC_NEW_ARRAY(char, MCLBYTES)` external buffer or guard CBMC-unread header writes with `#ifdef NATIVE_SHIM_H` (`pitfalls.md` 3).
   - `-DMEMCPY_TRACK` followed by a switch on a copied header byte explores every dispatch arm on arbitrary bytes: target the post-dispatch function directly (`pitfalls.md` 3).
4. **`symex` dominated by mbuf or string library loops**:
   - Switch from `common/mbufkit.h` + `kern/uipc_mbuf*.c` to loop-free contract models (`common/mbufcontract.h`), proving mbuf primitives separately (`net/mbuf_*`). Never exceed 2 mbuf segments (`MBUFKIT_MAXSEG 2`).
   - Give strings constant shapes per branch or replace `strlcpy`/`bcmp`/`bcopy` with loop-free region-check models (keeping real loops under `#ifdef NATIVE_SHIM_H`; `pf/pf_addrule`, `netinet6/nd6_consumers`).
5. **`symex` / `vars` grow with a loop in the function under test**:
   Add a loop contract in `<target>/loops` (recipe in `README` "When a run exhausts time or memory", item 3; get loop IDs from `CBMC_DRY=1`; builtin C types only—no `u_char` typedefs, no macros, no `__CPROVER_pointer_object`).
   - **When NOT to use a loop contract**: (a) the loop body allocates objects (`assigns` cannot name them), or (b) pass 2 relies on unvisited bytes validated in pass 1 (`net/pppoe_disc`, `net/sppp_lcp_rcr`). Use `--unwindset` on a small packet and state the bound in `"Not covered"`.
6. **Queue/tree macro loops (`TAILQ_FOREACH_SAFE`, `RBT_*`) unwinding hundreds of times**:
   Count `"Unwinding loop"` lines per ID in `$W/check.out` and add explicit `--unwindset` bounds (`pf/pf_addrule`: timeout -> 35 s). For `kern/subr_tree.c`, replace `rb_n2e`/`rb_e2n` integer casts with `char *` pointer arithmetic models (`pf/pf_sourcelim_add`), or abstract hot queues as ghost membership arrays (`common/procsched.h`: 5.5M vars -> comparisons).
7. **Solver-bound (~0.5M–2M vars) after steps 1–6**:
   Add `--sat-solver cadical` to `opts` (1.3–1.6x speedup; rescues `tcp_reass` and `tcp_dooptions`). If still too slow, split at an internal interface into caller-guarantees + callee-assumes targets (`netinet6/ip6_hopopts_input` + `netinet6/ip6_hopopts`).
8. **Sequence-number / symbolic-order state, loop cleanups, or 150k-goal coverage**:
   - TCP/ordered lists: use a constant base placing wrap-around inside the data, fixed list order, and 1-item inductive step with closure check (`soundness.md` 5).
   - Behavior-preserving loop cleanup: prove 1 loop iteration equivalent (`references/equivalence.md`).
   - Location coverage (`--cover location`) timing out on large concurrency targets: check safety with `CBMC_NO_COVER=1` and verify anchors with `sh .claude/skills/kernel-proofs/references/concurrency/anchors.sh <target> [override_dir]`; report as `"no failures, anchors reached"` (never call `CBMC_NO_COVER=1` alone `VERIFIED`).

---

## 3. Critical Kernel & CBMC Traps (Check Before Writing Any Harness)

These six silent traps cause the majority of wasted runs and false proofs. Full catalogue with quick symptom lookup: `references/pitfalls.md`.

1. **amd64 `atomic_*` functions are inline assembly—CBMC silently ignores them!**
   In `sys/arch/amd64/include/atomic.h`, `_atomic_*` and `x86_atomic_*` (`#define atomic_setbits_int x86_atomic_setbits_u32`, `atomic_clearbits_int`, `atomic_inc_int`, `atomic_dec_int_nv`, `atomic_cas_uint`, `membar_*`) are `static inline` `__asm volatile(...)`. **CBMC emits no warning, puts nothing on `NOBODY`, and leaves memory completely unchanged!**
   - Always run `grep -E 'atomic_|refcnt_|membar_'` on the kernel code under test.
   - For `#include`d kernel files, include `<sys/atomic.h>` first, then `#undef` and `#define` the used operations to plain C (or scheduler `env_run()` hooks) *before* `#include "kernel_file.c"` (see `uvm/s1_1_174_flush_failed/harness.c` and `common/procsched.h`).
   - If using `<target>/replace`, match the exact underlying header function name and return type (`_atomic_sub_int_nv` returns `unsigned long`; `atomic_setbits_int` is `x86_atomic_setbits_u32`). Beware: in separately compiled `sources` files, `static inline` header copies become `name$link1` and evade `replace`/`nobody`!
2. **`sources` + `keep` vs. `included` (`#include "foo.c"`)**:
   - Prefer `included` (with empty `sources` and `keep`) when you need `static` functions, file-private types/macros, macro redefinitions (`atomic_*`, `FFS2`, `curproc`), or `nobody` stripping of header `static inline` helpers (`counters_inc` becomes unstrippable `counters_inc$link1` in `sources`).
   - **Exception 1 (`sys/dev/usb/`)**: Never put `sys/dev/usb/*.c` in `included` (`-I$SYS/dev/usb` shadows `-I$W/included`; use `sources` + `keep`).
   - **Exception 2 (unguarded headers)**: `ufs/ufs/inode.h` and `sys/specdev.h` lack include guards. Put `common/once` in `<target>/incdir` when needed, do not re-include UFS headers separately in `harness.c`, and if a target needs static/private functions from two UFS `.c` files, copy the helpers verbatim and add a `check_copies.sh` script (`references/persistence/symlink_persist/check_copies.sh`).
   - **Exception 3 (private quote-includes `#include "foo_local.h"`)**: Never put `sys/...` in `incdir` (it shadows `$W/included/`). Put a forwarding header `<target>/inc/foo_local.h` and list `inc` in `<target>/incdir`.
3. **CBMC 6.8 union-of-pointers bug (`ip->i_din2`, `ip->i_e2fs`, `ip->i_e2din` in `ufs/ufs/inode.h`)**:
   CBMC 6.8 reads any non-first member of a union of pointers through a struct pointer as **arbitrary garbage** and writes to `invalid_object` (diffblue/cbmc#9447)—breaking both **ext2fs** (`ip->i_e2fs`, `ip->i_e2din`) and **UFS2** (`ip->i_din2` / `DIP()` in `#ifdef FFS2` functions such as `ffs2_balloc` and `ffs_vfsops.c`). Whenever testing UFS/FFS/ext2fs code, put `#define union struct` before kernel headers (when union members do not alias; `references/persistence/symlink_persist/harness.c`), `#define FFS2 1` when UFS2 code is touched, and drive `UM_UFS1` vs. `UM_UFS2` nondeterministically rather than dropping UFS2 into `"Not covered"`.
4. **`<target>/opts` safety checks (arithmetic OFF by default; NEVER disable core checks)**:
   `cbmc.sh` passes `--no-standard-checks` and enables `--pointer-check --bounds-check --unwinding-assertions`.
   - Signed overflow, undefined shifts, unsigned wrap, and narrowing conversions are **not** checked unless added to `<target>/opts`. Whenever the target computes offsets, masks, ages/expiries, or sizes, add `--undefined-shift-check` and `--signed-overflow-check` (plus `--conversion-check` when narrowing) to `opts` (`pf/pf_sourcelim_add`, `net/rtm_metrics`).
   - **Never put `--no-pointer-check`, `--no-bounds-check`, or `--no-unwinding-assertions` in `<target>/opts`**—doing so silently blinds the entire target to NULL/UAF/OOB defects. If an *unchanged* helper in the same file has an unrelated pre-existing buffer-cast bug (e.g. a 512-byte stack buffer cast to a 4,096-byte union), isolate/stub that unrelated helper via `replace`, document it in `"Not covered"` and `FINDINGS`, and keep `--pointer-check` active on the code under test.
5. **Native engine (`native.sh`) differences from CBMC**:
   - `CBMC_NEW` zeroes memory under CBMC, **but fills memory with `0xbe` natively**—explicitly initialize every field the code reads (`m_next`, `m_nextpkt`, flags).
   - `<target>/replace` does **not** override functions defined in `common/` (`pool_get`, `pool_put`) during `native.sh` runs—guard call-count assertions with `#ifndef NATIVE_SHIM_H`, or `#define pool_get model_pool_get` after `<sys/pool.h>`, and always set `pool.pr_size`.
   - Range-only CBMC models (`-DMEMCPY_TRACK`, custom `bcopy`/`strlcpy`) copy no bytes under CBMC; under `#ifdef NATIVE_SHIM_H` they must perform the real copy so ASan/MSan test real data movement.
   - Bound unconstrained `nondet` timestamps/counters (e.g. `< (1ULL << 40)`) so native UBSan does not trip on unrelated signed time arithmetic.
6. **When `cbmc.sh` is mandatory vs. standalone `.c` models**:
   Every target under `regress/sys/cbmc/` **must** run through `cbmc.sh` (never raw `cbmc`, `goto-cc`, or a private script copy). Direct `cbmc` (`timeout 60 cbmc ...`) is used **only** for standalone 50–100 line mathematical models outside `regress/sys/cbmc/` (loop-step equivalence in `references/equivalence.md`, counter retry policies in `references/policy.md`), and never by a subagent budgeted to build a `regress/sys/cbmc/` target.

---

## 4. Proving a Fix or Reviewing a Patch

Use this workflow whether proving your own fix or reviewing a patch from the user or a peer session:

1. **Stage without dirtying `sys/` during exploration**:
   Save external patch text to scratch, diff it against commits already on the branch, and apply it to copies in a flat scratch directory for `CBMC_OVERRIDE_DIR=<dir>`.
   - `CBMC_OVERRIDE_DIR` matches files **by basename in one flat directory** (not `sys/...` subdirectories), and only overrides files listed in `sources` or `included`.
   - If the patch adds/changes a prototype in a `.h` header, either stage that header via `included` + `CBMC_OVERRIDE_DIR` or inline the updated prototype into the staged `.c` copy (`mkp9fix.py`); watch `CBMC_DRY=1` for `"implicit declaration"` warnings (`int` truncation creates phantom loops!).
   - If the patch was written against an older base, apply hunks by hand to current source and note any adaptation in your reply.
2. **Enumerate files, hunks, review risks, and bidirectional properties BEFORE writing any harness**:
   Account for every item below in your final verdict (`soundness.md` 7):
   - **Every modified `.c` file and every diff hunk (`H1 .. HK`)**:
     - *Multi-file patches (no producer-only shortcuts)*: Compile **every** `.c` file modified by the patch. When File A sets a flag/ref/state and File B consumes or enforces it (e.g. `ffs_vfsops.c` setting `MNT_KEEPRDONLY` for `vfs_syscalls.c`, or `mpi.c` setting `sc_dma_pinned` for `mpi_pci.c`), either compile both together or build **paired producer + consumer sibling targets** sharing the exact contract predicate. Proving only that File A sets a flag proves nothing about whether File B honors it.
     - *Real callers over toy helper sequences*: Never prove trivial counter/helper functions (`vn_exec_hold`/`rele`) via a hand-balanced call sequence in `main()` when the patch's real hazard is ref balance across callers (`kern_exec.c`, `exec_elf.c`, `exec_script.c`)—compile and drive the real callers.
     - *Dual `#ifdef` twins (`ffs1_balloc` + `ffs2_balloc`)*: When a patch edits both UFS1 and `#ifdef FFS2` UFS2 (or IPv4 and `#ifdef INET6`), enable `#define FFS2 1` (`+ #define union struct` for UFS inodes) and select the variant nondeterministically so **both** hunks run.
   - **Open review notes & commit caveats**: Read any review note or commit caveat first. **Never side-step the exact suspected hazard with degenerate NULL/empty scaffolding** (e.g. fixing `a_tvp = NULL` when an existing-target `tvp != NULL` race is the concern, leaving `allprocess` empty when a modified loop walks processes, or stopping below a caller that may `panic()` on the new error return).
   - **Bidirectional ("iff") properties—never one-sided `if (fail)` or range-only bounds**:
     - Assert **both** *(a)* the buggy/failing/short case is rejected or unwound with **exact** resource accounting (`released == 1` or `refs == initial`, never `released <= 1` which permits `0`/leaks!), **and** *(b)* valid/complete/non-failing inputs still succeed (`error == 0`, work performed) and match the **exact** specification formula (not merely `min <= r <= max`, which `return min;` trivially satisfies!).
   - **Zero copied patch code in `harness.c`**: Never copy, inline, or re-type lines added or modified by the patch into `harness.c` (neither inside a helper like `writer_resumes()` copying `bufq_wait`'s `wakeup`, a manual expansion of `taskq_destroy`, nor an `expect = ...` formula copying the patch's boolean expression). Call the real kernel functions directly (using a mocked `msleep` hook if you need an actor to run mid-wait).
   - **What the change could break & specialized invariants**: Callers' assumptions, new `KASSERT`s, error/cleanup paths when work moves ahead of a failure point (`ext2fs_makeinode`'s `bad:` path), lock invariants derived from **actual callers** (not struct comments alone), plus **deadlock / lock-order / lost-wakeup / bounded liveness** (`references/concurrency.md`), **dirty-mark persistence & write ordering** (`references/persistence.md`), **retry bounded termination & fairness** (`references/policy.md`), or **single-step equivalence** (`references/equivalence.md`).
   - Give every property a **distinct assertion message** so failure lists identify exact broken properties.
3. **Establish the Four-Point Patch Proof (`mutant_prefix` Alone Is a Keyhole Trap)**:
   Reverting the whole patch in `mutant_prefix/` fails as soon as *any single hunk* runs—even if 95% of a 600-line patch or 2 of 4 `goto out` hunks in a 7-line patch are dead code! Every patch proof therefore requires **all four** points below:
   - **(a) Patched / fixed code**: `VERIFIED`, with `must_reach` anchors in every modified function/branch quoting text **kept by unpatched, patched, and all mutant versions**.
   - **(b) Whole pre-patch (`mutant_prefix/`)**: `VIOLATED` *specifically on the assertion(s) for the defect* (compare failed assertion texts, not just `VIOLATED`).
   - **(c) Per-hunk / per-guard forward mutants (`mutant_hunk1_<name>/`, `mutant_hunk2_<name>/`, ...)**: Built from the **patched** file by reverting or weakening **one hunk or guard at a time** while keeping all other hunks patched. Every hunk mutant must be `VIOLATED` on the assertion that hunk protects—a surviving hunk mutant (`UNQUALIFIED`) immediately exposes an unreachable early-exit hunk, an unexercised `#ifdef`/`FFS2` twin, or patch logic duplicated in `harness.c`!
   - **(d) Over-correction mutant (`mutant_overcorrect_<name>/`)**: Built from the **patched** file by pushing the fix too far (e.g. `if (1) return EIO;`, always refusing I/O, always returning early, or returning constant `minto`). Must be `VIOLATED` on your normal-path preservation assertion!
   - **Run the zero-budget structural audit before concluding**:
     ```sh
     sh .claude/skills/kernel-proofs/references/audit_patch_proof.sh <patch.diff> <target1> [target2 ...]
     ```
     Fix every `[FAIL]` (`MISSING_C_FILE`, `UNKEPT_PATCH_FN`, `UNCOMPILED_IFDEF`, `NO_FORWARD_MUTANTS`, `NO_OVERCORRECT_MUTANT`, `COPIED_PATCH_CODE`, `WEAKENED_OPTS`) and verify every `[WARN]` (`HUNK_UNANCHORED`, `ONE_SIDED_MAIN_ASSERTS`, `WEAK_UPPER_ONLY_ASSERT`).
   - **Honest `FULL` vs. `PARTIAL` scope labeling**: If solver cost or architecture genuinely prevents compiling every modified `.c` file or exercising every hunk within budget, label the verdict **`VERIFIED (PARTIAL: X/Y .c files, M/K hunks)`** at the top of the note and report—never report unqualified `VERIFIED` on a partial/keyhole proof.
   - *Scoped-window fixes*: Record entry into the claimed state window in a ghost flag, gate the fix's assertion on it (proving an anchor reaches inside the gate!), and keep an ungated target (`expect` `VIOLATED`) if the out-of-window issue remains open (`soundness.md` 10).
   - *Large patches under the existing suite*: Run a control tree alongside the patched tree, inspect each target's `sources`/`included` to separate *"compiles changed code and passes"* from *"compiles no changed code (proves nothing new)"*, and compare exact failed-property sets (`soundness.md` 11).
4. **If the patch as sent has a defect**:
   Write the corrected fix and demonstrate on the **same harness**: patch-as-sent `VIOLATED` -> corrected fix `VERIFIED` -> mutant of corrected fix `VIOLATED`. Rerun that triad yourself before reporting.
5. **Report cleanly and keep evidence rerunnable**:
   - Every numbered property from Step 2 ends in one of three states: **proved by harness + mutant**, **checked by reading** (explicitly labeled as reading), or **open**. Never drop a property via `"not modelled"` (`soundness.md` 7).
   - Include the mandatory limits block with every verdict (`soundness.md` 12): memory model (sequential consistency), all bounds (sizes, writers, pages, steps, `ENV_BURST`), claims checked by reading, and any target ending `UNQUALIFIED`, OOM, or without a verdict.
   - Commit patch-review harnesses in closed, rerunnable form: patch and mutants stored as diffs next to the harness with an application/runner script and any trace decoder used (`references/persistence/symlink_persist/run.sh`; `soundness.md` 8). Keep harnesses that require a changed C signature in scratch until after the kernel patch commit.

---

## 5. Picking Targets, Triaging Findings & Escalation Rules

### Picking High-Payoff Targets
Best return on effort in this tree:
1. **Loops walking untrusted bytes**: TLV/option/tag parsers, routing/ioctl table validators, filesystem on-disk metadata readers (`udf`, `ext2fs`, `msdosfs`, `ffs`).
2. **Two-pass validate-then-act code**: Verify pass 2's assumptions actually match pass 1's checks.
3. **Ownership-transfer error paths** (`m = NULL; goto done`, DMA map load/unload unwinds): cheap and high-yield with `--memory-leak-check`.
4. **Attach/detach and ioctl dispatch** with small callee surfaces (`usb/*`, `ahci/*`, `net/bpe_add_addr`).
5. **Patches moving work or dirty marks across failure/visibility boundaries** (`references/persistence.md`).
6. **Shared-object invariants split three ways**: (a) **producer** establishing the invariant on *every* exit path including early returns (`netinet/arp_rtrequest`), (b) **consumers** assuming it (`netinet/arp_consumers`), and (c) **lookups** ensuring unvalidated objects aren't handed to consumers (`netinet/arp_proxy`).
7. **Data-structure invariant preservation & conservation** (`netinet/tcp_reass`, `tcp_sack_holes`, `sched/*` with `common/procsched.h`): remember inductive closure (`soundness.md` 5) and test degenerate caller-admitted inputs first (length 0, empty list, `start == end` as on a data-less FIN).
8. **Concurrency protocols**: Many concurrent symptoms (including KASAN reports) are sequential state/lock-protocol violations—**always try a sequential harness with nondeterministic "another thread did X at sleep/unlock" first** (`vfs/s1_1_98_vn_lock`, `uvm/s1_1_172_get_wait`, `sysv/semop`), an order of magnitude cheaper than full interleaving (`sched/exit_lifetime`, `uvmsched.h`, `lwsched.h` in `references/concurrency.md`).

Avoid huge monolithic state machines or function-pointer-heavy layers without splitting at an internal interface whose caller guarantees fit in two lines.

### Deciding What Is a Finding
Sort every reported failure into one of three buckets before acting:

1. **Harness artifact (NOT a finding)**:
   Failing state cannot occur in the kernel (uninitialized global like `ip6counters`, arbitrary struct field the kernel always sets, `v_tag = 0` skipping `VT_UFS`, hundreds of post-loop-contract failures from a weak invariant). Require concrete external input bytes (wire packet, disk image, syscall/ioctl args) traced via `CBMC_TRACE=1`. No reachable external input -> fix the harness.
2. **Undefined behavior without memory effect**:
   Pointer arithmetic forming an out-of-bounds pointer before comparing (`ptr + len > end` in `rtm_xaddrs`, `nd6_options`, `rsn_parse`), or signed overflow / shift UB. Follow `README` *"When the only failures are pointer arithmetic"*: rewrite as length comparisons (`len > end - ptr`) in a scratch copy first to confirm `VERIFIED`, build a dereference-failing `mutant/`, commit the kernel cleanup separately, and save pre-fix source in `mutant_prefix/`.
3. **Real defect with a memory, crash, logic, or resource effect**:
   Confirm **three ways** before declaring it:
   - Read the kernel source and write down the concrete triggering input and caller path;
   - Reproduce `VIOLATED` under `cbmc.sh` (with `CBMC_TRACE=1`);
   - Reproduce `FINDING` under `native.sh` on the pre-fix source (adding a seed under `native/seeds/<target>/` if the fuzzer needs multi-byte magic tags; `clang` + `libclang-rt-18-dev` required).
   Then **stop and check "Things Only the User Decides" below**.

- **Native-only UBSan observations** in pass-through code (e.g. `rtm_setmetrics`): record in `regress/sys/cbmc/FINDINGS`; do not silently paper over real kernel UB, though do bound the harness's own synthetic clocks/counters.
- **Kernel fix quality**: Write kernel diffs in idiomatic OpenBSD style matching neighboring code—never contort a kernel fix just to preserve a `must_reach` anchor string.
- **Archaeology before changing an apparently dead or wrong check**: Check *every* entry path including `goto` labels (`rtm_output`'s family check looked dead on `RTM_CHANGE` but was live via `goto change` from `RTM_ADD`!), and fetch commit history from the public mirror:
  ```sh
  git init --bare <scratch>/obsd.git
  git -C <scratch>/obsd.git fetch --filter=blob:none https://github.com/openbsd/src master
  git -C <scratch>/obsd.git log -L '/<pattern>/,+6:sys/path/file.c'
  ```

### Things Only the User Decides (Mandatory Stop Points)
Resolve harness, model, cost, and subagent problems yourself. **Stop and ask the user** for these five cases only:
1. **Anything potentially exploitable by an untrusted party** (remote peer, unprivileged local user, on-link host; note that root-only mount/route defects may be judged public by the user, so state the required privilege/setup clearly):
   **The branch is on GitHub. DO NOT commit or push the fix, a `mutant_prefix/`, or any comment/commit text describing the defect.** Report it privately to the user, offer a private patch + description, and wait.
2. **A fix that could reject input OpenBSD accepts today** (e.g., removing the early `break` in `rtm_xaddrs`).
3. **Policy questions**: whether reachable `panic()` on corrupt on-disk/input data counts as a finding, or whether to draft large new validators (`ffs_mountfs`).
4. **Changing a deliberate historical check** (present the git archaeology and propose it cleanly).
5. **Opening pull requests** (never open one unasked).

*(If a stop hook asks you to commit a dirty tree while subagents are mid-run or a fix is embargoed, do **not** commit half-finished or embargoed files—state why in one line.)*

---

## 6. Verifying Any Target (15-Point Pre-Commit & Hand-Back Audit)

Treat every target—whether handed back by a cheaper subagent, built by a subagent on your own model, or written by you—as an unverified claim until you run all 15 checks:

1. **Rerun both engines**: `sh suite.sh -m <target>` and (when clang/fuzzer runtime is installed) `sh native.sh <target>`. Compare against reported results.
2. **Audit `must_reach`**: Anchors must sit inside deep, distinct branches of the function under test (first line of statements/conditions, never labels, kept by all mutants)—never just at function entry.
3. **Audit `NOBODY` word by word**: Every name on `NOBODY` returns an arbitrary value and has **zero side effects**. Hardware registers, `printf`, `spl*`, and pure counters are fine; anything that fills an out-parameter, takes/releases a lock protecting checked state, sleeps (in concurrency targets), or frees/consumes memory **must** be modelled. Also verify no function defined in an `included` file was accidentally silenced in `nobody`.
4. **Compare bounds against code constants and integer widths**: Check if packet sizes, segment counts, or loop bounds were shrunk. Compare bounds against every constant the function tests against (`MHLEN`, `EXT4_EXT_DEPTH_MAX`) and every narrower integer width storing input-derived counts (`uint16_t` count into `uint8_t` needs 256). List unreachable constants/widths in `"Not covered"` (`soundness.md` 2).
5. **Audit every model against the real kernel function**: Open the real callee and list all return/error values, out-parameter writes (and when left unwritten), frees/replacements, sleeps, and locks (`soundness.md` 4). Verify the model covers all of them (or documents omissions) and performs real data movement under `#ifdef NATIVE_SHIM_H`.
6. **Verify caller assumptions in `sys/`**: Open every caller and verify each input restriction; cite `caller_fn` + quoted check text (not fragile line numbers alone) in `harness.c`.
7. **Audit guard/hunk enumeration, over-correction mutants, and `audit_patch_proof.sh`**: List every input-bounding guard (and for a patch target, every diff hunk across every modified `.c` file); verify each has a forward mutant built from **current/patched** source plus a `mutant_overcorrect_*` mutant proving normal-path preservation, check the exact `FAILURE` assertion line printed under `suite.sh -m` (`soundness.md` 6), verify `opts` never disables `--pointer-check`/`--bounds-check`/`--unwinding-assertions`, and for patch targets run `sh .claude/skills/kernel-proofs/references/audit_patch_proof.sh <patch.diff> <target...>` (must report zero `[FAIL]` lines, or explicitly label the result `PARTIAL: X/Y .c files, M/K hunks`).
8. **Verify concrete counterexample inputs via `CBMC_TRACE=1`**: Never accept hand-computed inputs or `sizeof` claims without trace or compiler confirmation.
9. **Verify no unguaranteed input restrictions**: Setting `v_tag = 0` or omitting flags real callers pass can skip fast paths and hide bugs (`soundness.md` 11).
10. **Read `harness.c` top comment as a stranger**: Must be self-contained—strip references to `"the brief"` or `"the report"`, and ensure zero hints of any embargoed lead.
11. **Account for every `UNQUALIFIED` (surviving) mutant**: Do **not** silently swap a surviving mutant for one that dies. Classify every survivor in `README` (`soundness.md` 6):
    - *(a) Equivalent/redundant*: name the other kernel check or statement (`memset`) that implies it;
    - *(b) Missing property*: add the missing assertion, or record why it is benign;
    - *(c) Masked by a bound/assumption/model*: record the hole under `"Not covered"` (optionally keep documented survivors in `survivor_<name>/` so `suite.sh -m` stays green).
12. **`grep -n __CPROVER_assume <target>/harness.c`**: Every hit must be either a cited caller guarantee before the call, `__CPROVER_assume(0)` ending a non-returning `panic`/exit model, or a justified inductive-state assumption (`soundness.md` 2, 3, 5)—never a silent loop/read cut inside a callee model.
13. **Check existential paths for MORE-execution artifacts**: Confirm anchors and mutant kills aren't reached solely via impossible `NOBODY` return values or uninitialized kernel fields.
14. **Verify directory closure**: Every `#include "..."`, diff, helper script, and config file referenced by the target resides inside the repository.
15. **Audit post-call teardown**: Ensure lines after the call under test free **only** scaffolding allocated by the harness before the call (`soundness.md` 9).

---

## 7. Orchestrating Subagents & Operating Rules

### The Orchestrator Loop
1. **Pick targets** (Section 5).
2. **Grep-verify every fact before writing a brief**: Grep every function name, parameter type, struct member, `#ifdef` guard, `atomic_*` call, and compile-time `sizeof`/`offsetof` you put in a brief.
3. **Delegate 1 target per subagent in parallel** using `references/brief-template.md` (3–4 concurrent subagents fit a 4-core / 15 GB host when no full suite is running; each runs 1 `cbmc.sh` job at a time with `CBMC_BUDGET=25`).
4. **Audit every hand-back yourself** with the 15-point checklist (Section 6).
5. **Fold lessons back**: Turn every `"README gap"` a subagent reports into a `README` edit, a shared `common/`/`cbmc.sh` improvement, or an entry in `references/pitfalls.md`.
6. **Commit yourself (subagents never commit)**:
   - Public kernel fixes in their own standalone commits first;
   - Target directories (with `expect`, `mutant_*/`, `mutant_prefix/` if public, and `README` entry) in separate commits;
   - Shared framework edits (`common/`, `cbmc.sh`, `native.sh`, `suite.sh`, `loopmap.py`) **only after** `sh selftest/run.sh` (~3 min) and `sh suite.sh -j 3 -m` pass;
   - No model names in commits or files.
7. **Update `regress/sys/cbmc/FINDINGS`** with anything still open (unfixed findings, read-only observations, target gaps). Findings fixed in the same round with a committed `mutant_prefix/` belong in the target's `README` entry, not `FINDINGS`.

### Model Tier Routing
Route work by subagent capability tier rather than wasting frontier budget on mechanical targets or starving complex targets on small models:

| Task Shape | Subagent Tier | Guidance |
|---|---|---|
| Target closely matching an existing worked example (flat-buffer / ioctl validator, simple attach/detach) | **Fast / Light tier** (e.g. Haiku, Flash, Helium Low) | Name exact `README` sections and 1–2 closest target directories in the brief |
| Read-only sibling sweep after a fix | **Fast / Light tier** (read-only) | Treat output strictly as a candidate list (~50% false-positive rate on caller checks); verify each candidate yourself |
| Multi-step / stateful target, producer/consumer/lookup split, patch-to-target with mutants, mechanical suite porting, git archaeology | **Workhorse / Mid tier** (e.g. Sonnet, Helium Medium, Neon Medium) | Give pre-verified struct sizes, caller guarantees, and `atomic_*`/`#ifdef` notes in the brief |
| Full patch-series review (split 1 subagent per claim family) or novel multi-thread concurrency/liveness proof | **Frontier / Orchestrator tier** (your own model as subagent) or strong Mid tier | Require counterexamples decoded to `thread + file:line` and closed rerunnable diffs/scripts |
| Shared framework changes (`common/`, `cbmc.sh`, `native.sh`), first model of a new kernel subsystem, unsolved solver-cost bottleneck | **You directly** (never subagents) | Build and verify the first exemplar yourself, document it in `README`, then delegate siblings |

**Two-attempt stall rule**: If a cheaper subagent stalls or exhausts budget after two attempts, **do not** simply relaunch it with a bigger budget. Read its `[scratch]/NOTES` and `PHASE` line, solve the framework or cost-ladder blocker yourself (Section 2.3), record the recipe in `README`, and then re-delegate.

### Operating Hygiene (Preventing Wasted Rounds)
- **Subagents never edit shared files**: `cbmc.sh`, `native.sh`, `suite.sh`, `loopmap.py`, `common/`, `selftest/`, `README`, `FINDINGS`, other targets, or `sys/` in place. They propose diffs in their report. Never edit `cbmc.sh` or `suite.sh` while a suite run is active (`sh` reads scripts incrementally by byte offset!).
- **Inline budget env vars & writable scratch paths**: Shell state does not persist across tool calls, and subagent sandboxes often mount the parent agent's session directory read-only while allowing `/tmp`. Use `/tmp/cbmc-<target_slug>` for subagent `[SCRATCH_DIR]` / `CBMC_BUDGET_FILE` (if a subagent finds an assigned budget path read-only, it should redirect to `/tmp/cbmc-<target_slug>/budget` and note the path in its report). Prefix **every** `cbmc.sh` / `suite.sh` invocation with `CBMC_BUDGET_FILE=<scratch>/budget CBMC_BUDGET=25` (`cbmc.sh` defaults to 20 if `CBMC_BUDGET` is unset), and run `CBMC_DRY=1 sh cbmc.sh <target>` (free, unbudgeted) after every edit before running the solver. Note that `suite.sh -m` already prints the first 5 `FAILURE` lines under each mutant, so subagents need not rerun mutants individually just to read assertion texts.
- **Timeouts and async background runs**: Never wrap `cbmc.sh` in outer `timeout(1)` and never background with shell `&` or `nohup` (killed runs count against budget and can orphan `cbmc`). Use `<target>/timeout` (set to ~1.5–2x quiet check time when >150 s, as 3–4 parallel jobs double wall times) or `CBMC_TIMEOUT`, and use your tool's async/background execution with a timeout exceeding `CBMC_TIMEOUT * (1 + num_mutants)`.
- **Crash/restart resilience**: Subagents must append `[scratch]/NOTES` after every run (what changed, `PHASE`/`RESULT`, next step). After an environment restart, check `git status`, `which cbmc`, and `[scratch]/NOTES`, then resume unfinished work rather than restarting from scratch.
- **Running the full suite**: `sh suite.sh -m` takes ~3.5–4 hours at `-j 1`; run `SUITE_LOGDIR=<scratch>/suite_logs sh suite.sh -j 3 -m > <scratch>/suite.out 2> <scratch>/suite.err` on a 4-core / 15 GB host (~4 GB peak per job). If interrupted, pass only targets missing `"done <name>"` in `suite.err` back to `suite.sh`.
- **After every upstream merge**: Beyond fixing loud compile/anchor/mutant breaks (`pitfalls.md` 6 & 7), always run:
  ```sh
  sh .claude/skills/kernel-proofs/references/models_changed.sh <pre-merge-commit>
  ```
  - `CHANGED` / `GONE` lines flag kernel functions that targets **model** whose real body changed upstream (targets stay silently `VERIFIED` on stale axioms—audit every listed model, e.g. `uao_reference` gaining `KASSERT(uo_refs > 0)`).
  - `KEPT` lines flag changed kernel functions that targets check with their **real body**: if upstream fixed a bug there and our target had been `VERIFIED`, the harness had a hole (`soundness.md` 9)—find and close the hole, keeping the pre-fix hunk as a mutant.
- **Missing tools in a fresh environment**: Framework expects **CBMC 6.8.0** (Ubuntu 24.04 `.deb` from `diffblue/cbmc` GitHub releases; `dpkg -i`, plus `apt-get update && apt-get --fix-broken install` or `dpkg -i --force-depends` if `bash-completion` is absent) and **`clang` + `libclang-rt-18-dev`** (with `llvm` for `llvm-profdata`/`llvm-cov`) for `native.sh`. Ask user permission before installing packages.

---

## 8. Reference Materials Index

- `references/brief-template.md` — Copy-and-fill subagent brief template (5-phase workflow, protective rules, clause rationale table, and restart-resume template).
- `references/soundness.md` — Full soundness rules: MORE vs. FEWER executions, bounds as assertions, assumptions, models as axioms, inductive closure, mutant enumeration & survivor triage, patch-review accounting, rerunnable evidence, teardown leak traps, window gating, large-patch control runs, mandatory verdict limits.
- `references/pitfalls.md` — Quick symptom jump table + detailed symptom/cause/fix entries across false passes, false failures, solver cost, loop contracts, subagents, framework/merges, mutants, and unmodelled checks.
- `references/concurrency.md` — Concurrency proofs: sequential sleep/unlock protocol models (`vfs/s1_1_98_vn_lock`, `sysv/semop`), critical-section ghost-list invariants (`common/procsched.h`, `sched/*`), step-by-step multi-actor interleaving (`sched/exit_lifetime`), `concurrency/uvmsched.h` (safety), `concurrency/lwsched.h` (deadlock, lock ranks, liveness), lock-free readers, ghost data-loss versions, and `concurrency/anchors.sh`.
- `references/persistence.md` — Dirty-mark persistence and crash/visibility write ordering via dual ghost dinodes (`odin` vs. `odin_sync`); self-contained runnable example in `references/persistence/symlink_persist/run.sh`.
- `references/policy.md` — Standalone counter-environment models for bounded retry liveness (`holds at N, fails at N-1`), multi-actor victim fairness, wait-path enumeration, and paired runtime tests.
- `references/equivalence.md` — Proving behavior-preserving loop cleanups by 1-step induction over arbitrary states (`references/equivalence/readdir_step.c`).
- `references/audit_patch_proof.sh` — Zero-budget structural auditor for patch proofs: checks modified `.c`-file coverage, real-body compilation & `#ifdef` activation (`FFS2`, `NFSSERVER`, etc.), per-hunk anchor proximity, forward per-hunk + `mutant_overcorrect*` mutants, copied patch lines in `harness.c`, weakened `opts`, and one-sided `main()` assertions.
- `references/models_changed.sh` — Post-merge detector for silently stale harness models (`CHANGED`/`GONE`) and harness holes exposed by upstream fixes (`KEPT`).
- `regress/sys/cbmc/README` — Framework mechanics (lines 1–816) and target catalogue (lines 817–end).
- `regress/sys/cbmc/FINDINGS` — Open kernel findings, read-only observations, and known target gaps.
