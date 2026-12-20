#!/bin/sh
# audit_patch_proof.sh <patch.diff> <target_dir> [<target_dir2> ...]
#
# Fast, zero-budget structural audit of one or more CBMC targets against the
# kernel patch diff they claim to prove.  Catches the seven failure modes seen
# in multi-agent patch-proof campaigns before spending solver budget or giving
# a patch "CBMC: full" credit:
#   1. MISSING_C_FILE       — modified sys/*.c file omitted from sources/included
#   2. UNKEPT_PATCH_FN      — modified C function omitted from keep or mocked
#   3. UNCOMPILED_IFDEF     — hunk inside #ifdef (e.g. FFS2) not enabled in target
#   4. HUNK_UNANCHORED      — diff hunk has no nearby must_reach anchor (dead hunk)
#   5. NO_FORWARD_MUTANTS   — only mutant_prefix/ exists (no mutant_<guard>/ or
#                             over-correction mutant to test hunks & normal path)
#   6. COPIED_PATCH_CODE    — added patch logic duplicated verbatim in harness.c
#   7. WEAKENED_OPTS / ONE_SIDED_MAIN_ASSERTS — --no-pointer-check in opts, or
#                             postconditions checked only inside a failure `if`
#
#Accepts target paths either relative to regress/sys/cbmc (e.g. ffs/s1_1_06_...)
# or relative/absolute filesystem paths.  Exit status: 0 if no FAIL lines,
# 1 if any FAIL line, 2 on usage error.

set -eu
if [ "$#" -lt 2 ]; then
	echo "usage: audit_patch_proof.sh <patch.diff> <target> [<target2> ...]" >&2
	exit 2
fi

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
top=$(git -C "$script_dir" rev-parse --show-toplevel 2>/dev/null || pwd)

exec python3 - "$top" "$@" <<'PY'
import os
import re
import sys

top = sys.argv[1]
diff_arg = sys.argv[2]
target_args = sys.argv[3:]

diff_path = diff_arg if os.path.exists(diff_arg) else os.path.join(top, diff_arg)
if not os.path.isfile(diff_path):
    print(f"audit_patch_proof.sh: diff not found: {diff_arg}", file=sys.stderr)
    sys.exit(2)

cbmc_root = os.path.join(top, "regress", "sys", "cbmc")
targets = []
for ta in target_args:
    for cand in (ta, os.path.join(top, ta), os.path.join(cbmc_root, ta)):
        if os.path.isdir(cand) and os.path.isfile(os.path.join(cand, "harness.c")):
            targets.append(os.path.abspath(cand))
            break
    else:
        print(f"audit_patch_proof.sh: target directory not found: {ta}", file=sys.stderr)
        sys.exit(2)

def read_text(p):
    return open(p, errors="replace").read() if os.path.isfile(p) else ""

def read_words(p):
    out = []
    for ln in read_text(p).splitlines():
        ln = ln.split("#", 1)[0].strip()
        if ln:
            out.extend(ln.split())
    return out

# Parse diff files, hunks, and added code lines
diff_txt = read_text(diff_path)
cur_file = None
patch_files = []
hunks = []  # (rel_sys_file, new_start, new_len, added_code_lines)
cur_hunk = None

for ln in diff_txt.splitlines():
    if ln.startswith("+++ "):
        p = ln[4:].split("\t", 1)[0].strip()
        p = re.sub(r"^[ab]/", "", p)
        if p != "/dev/null":
            cur_file = p
            if p not in patch_files:
                patch_files.append(p)
        else:
            cur_file = None
    elif ln.startswith("@@ ") and cur_file:
        m = re.match(r"@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@", ln)
        if m:
            ns = int(m.group(1))
            nl = int(m.group(2)) if m.group(2) is not None else 1
            cur_hunk = [cur_file, ns, nl, []]
            hunks.append(cur_hunk)
    elif cur_hunk is not None and ln.startswith("+") and not ln.startswith("+++"):
        code = ln[1:].strip()
        if code and not code.startswith(("/*", "*", "//", "{", "}")):
            cur_hunk[3].append(code)

patch_sys_c = [
    f[4:] if f.startswith("sys/") else f
    for f in patch_files
    if f.endswith(".c") and (f.startswith("sys/") or not f.startswith("usr."))
]

# Load target metadata
tdata = []
for td in targets:
    rel_name = os.path.relpath(td, cbmc_root) if td.startswith(cbmc_root + os.sep) else td
    inc = read_words(os.path.join(td, "included"))
    src = read_words(os.path.join(td, "sources"))
    keep = set(read_words(os.path.join(td, "keep")))
    nobody = set(read_words(os.path.join(td, "nobody")))
    rep_raw = read_words(os.path.join(td, "replace"))
    replaced = {x.split(":", 1)[0] for x in rep_raw if ":" in x}
    opts = read_text(os.path.join(td, "opts"))
    cfg = read_text(os.path.join(td, "config"))
    harness = read_text(os.path.join(td, "harness.c"))
    anchors = []
    for aln in read_text(os.path.join(td, "must_reach")).splitlines():
        aln = aln.strip()
        if aln and not aln.startswith("#") and ":" in aln:
            af, atxt = aln.split(":", 1)
            anchors.append((af.strip(), atxt.strip()))
    muts = sorted(
        d for d in os.listdir(td)
        if d.startswith("mutant") and os.path.isdir(os.path.join(td, d))
    )
    tdata.append({
        "dir": td,
        "name": rel_name,
        "included": inc,
        "sources": src,
        "keep": keep,
        "nobody": nobody,
        "replaced": replaced,
        "opts": opts,
        "config": cfg,
        "harness": harness,
        "anchors": anchors,
        "muts": muts,
    })

fails = []
warns = []

# 1. Modified .c file coverage
compiled_c = set()
for t in tdata:
    compiled_c.update(t["included"])
    compiled_c.update(t["sources"])

for cf in patch_sys_c:
    if cf not in compiled_c:
        fails.append(f"MISSING_C_FILE: sys/{cf} is modified by patch but not in included/sources of any target")

# Helper: locate enclosing C function and active #ifdefs at line `lno` in sys/<cf>
IMPORTANT_IFDEFS = {"FFS2", "NFSSERVER", "NFSCLIENT", "MULTIPROCESSOR", "INET6", "SMALL_KERNEL", "DIAGNOSTIC"}

def inspect_source_line(cf, lno):
    sp = os.path.join(top, "sys", cf)
    if not os.path.isfile(sp):
        return None, set(), []
    lines = read_text(sp).splitlines()
    fn_name = None
    in_fn = False
    ifdef_stack = []
    active_ifdefs = set()
    for i, raw in enumerate(lines, 1):
        s = raw.strip()
        m_if = re.match(r"#\s*ifdef\s+([A-Za-z0-9_]+)", s)
        m_ifd = re.match(r"#\s*if\s+defined\s*\(\s*([A-Za-z0-9_]+)\s*\)$", s)
        if m_if or m_ifd:
            ifdef_stack.append((m_if or m_ifd).group(1))
        elif re.match(r"#\s*(?:if|ifndef)\b", s):
            ifdef_stack.append("")
        elif re.match(r"#\s*endif\b", s):
            if ifdef_stack:
                ifdef_stack.pop()
        # KNF function definition: identifier at column 0 followed by '(' and not ending in ';'
        if re.match(r"^[A-Za-z_][A-Za-z0-9_]*\s*\(", raw) and not s.endswith(";"):
            cand = raw.split("(", 1)[0].strip()
            if cand not in ("if", "while", "for", "switch", "LIST_HEAD", "TAILQ_HEAD", "SIMPLEQ_HEAD", "RBT_PROTOTYPE", "RBT_GENERATE"):
                fn_name = cand
                in_fn = True
        if i == lno:
            active_ifdefs = {x for x in ifdef_stack if x in IMPORTANT_IFDEFS and x != "DIAGNOSTIC"}
            break
        if raw == "}":
            in_fn = False
    cur_fn = fn_name if in_fn else None
    return cur_fn, active_ifdefs, lines

# 2, 3, 4. Per-hunk function compilation, #ifdef activation, and anchor proximity
code_hunk_count = 0
for idx, (pfile, ns, nl, added) in enumerate(hunks, 1):
    if not pfile.endswith(".c") or not pfile.startswith("sys/"):
        continue
    cf = pfile[4:]
    if cf not in compiled_c:
        continue
    fn, req_ifdefs, src_lines = inspect_source_line(cf, ns + max(0, nl // 2))
    if fn:
        code_hunk_count += 1
        # Check at least one target compiles `fn` with its real body
        fn_kept = False
        for t in tdata:
            if cf in t["sources"] and fn in t["keep"]:
                fn_kept = True
            elif cf in t["included"] and fn not in t["nobody"] and fn not in t["replaced"]:
                # also check harness doesn't redefine it after/instead
                fn_kept = True
        if not fn_kept:
            fails.append(f"UNKEPT_PATCH_FN: hunk #{idx} modifies {cf}:{fn} (line {ns}), which is not kept/compiled with its real body")

        # Check #ifdefs
        for sym in sorted(req_ifdefs):
            enabled = any(
                re.search(rf"#\s*define\s+{sym}\b", t["harness"])
                or f"-D{sym}" in t["opts"]
                or re.search(rf"\b{sym}\b", t["config"])
                for t in tdata if cf in t["included"] or cf in t["sources"]
            )
            if not enabled:
                fails.append(f"UNCOMPILED_IFDEF: hunk #{idx} in {cf}:{fn} (line {ns}) requires #ifdef {sym}, which is not defined in target")

    # Check if any must_reach anchor matches within [ns - 6, ns + nl + 8]
    if src_lines and fn:
        lo = max(0, ns - 7)
        hi = min(len(src_lines), ns + nl + 8)
        window = "\n".join(src_lines[lo:hi])
        base = os.path.basename(cf)
        anchored = any(
            (af == base or af == cf) and atxt and atxt in window
            for t in tdata
            for af, atxt in t["anchors"]
        )
        if not anchored:
            warns.append(f"HUNK_UNANCHORED: hunk #{idx} in {cf}:{fn} (lines {ns}..{ns+nl}) has no nearby must_reach anchor — verify hunk is reachable and killed by a single-hunk mutant")

# 5. Forward & over-correction mutants check
all_muts = [m for t in tdata for m in t["muts"]]
forward_muts = [m for m in all_muts if m != "mutant_prefix"]
overcorrect_muts = [m for m in forward_muts if "overcorrect" in m or "always" in m]
hunk_or_guard_muts = [m for m in forward_muts if m not in overcorrect_muts]

if not forward_muts:
    fails.append("NO_FORWARD_MUTANTS: target only has mutant_prefix (or 0 mutants); add per-hunk/per-guard mutant_<name>/ AND mutant_overcorrect_<name>/")
else:
    if not hunk_or_guard_muts:
        fails.append("NO_HUNK_OR_GUARD_MUTANT: add at least one single-hunk/single-guard mutant (mutant_hunk1_<name>/ or mutant_<guard>/) built from patched code")
    elif code_hunk_count > 1 and len(hunk_or_guard_muts) < min(code_hunk_count, 6):
        warns.append(f"FEWER_MUTANTS_THAN_HUNKS: {len(hunk_or_guard_muts)} hunk/guard mutant(s) for {code_hunk_count} code hunks — revert one hunk at a time so dead hunks cannot survive")
    if not overcorrect_muts:
        fails.append("NO_OVERCORRECT_MUTANT: add mutant_overcorrect_<name>/ (e.g. always fail / always return min / extra ref) to prove normal-path preservation")

# 6. Copied patch code detection
IGNORE_PREFIXES = ("#include", "#define", "#ifdef", "#endif", "struct ", "int ", "void ", "u_int", "size_t ", "return ", "goto ")
for idx, (pfile, ns, nl, added) in enumerate(hunks, 1):
    if not pfile.endswith(".c"):
        continue
    for code in added:
        if len(code) < 22 or code.startswith(IGNORE_PREFIXES):
            continue
        # Ignore pure variable declarations like "int error = 0;"
        if re.match(r"^[A-Za-z_][A-Za-z0-9_\s\*]+;$", code) and "(" not in code and "=" not in code:
            continue
        for t in tdata:
            # Strip block comments from harness before searching
            h_nocomment = re.sub(r"/\*.*?\*/", "", t["harness"], flags=re.S)
            h_nocomment = re.sub(r"//.*", "", h_nocomment)
            if code in h_nocomment:
                fails.append(f"COPIED_PATCH_CODE: added diff line `{code}` from hunk #{idx} appears verbatim inside {t['name']}/harness.c")

# 7. Weakened opts & one-sided main() assertions
for t in tdata:
    for bad_opt in ("--no-pointer-check", "--no-bounds-check", "--no-unwinding-assertions"):
        if bad_opt in t["opts"]:
            fails.append(f"WEAKENED_OPTS: {t['name']}/opts contains `{bad_opt}`, suppressing core safety checks globally")

    m_main = re.search(r"\bint\s*\n?\s*main\s*\(void\)\s*\{(.*)", t["harness"], re.S)
    if m_main:
        mb = m_main.group(1)
        indents = re.findall(r"\n(\t+)__CPROVER_assert\s*\(", mb)
        has_else_assert = bool(re.search(r"\belse\b[^}]*__CPROVER_assert\s*\(", mb, re.S))
        # Also detect return value (error/ret/rv/r) checked ONLY inside `if (...)` with no `else`
        ret_in_if = bool(re.search(r"\n\t\t+__CPROVER_assert\s*\([^;]*\b(?:error|ret|rv|r|nd_repstat)\b", mb))
        ret_top = bool(re.search(r"\n\t__CPROVER_assert\s*\([^;]*\b(?:error|ret|rv|r|nd_repstat)\b", mb))
        if ((indents and all(len(tb) >= 2 for tb in indents)) or (ret_in_if and not ret_top)) and not has_else_assert:
            warns.append(f"ONE_SIDED_MAIN_ASSERTS: return/outcome assertions in {t['name']} main() sit only inside a conditional `if` with no `else`/normal-path assertion — verify an over-correction mutant dies")
        if re.search(r"__CPROVER_assert\s*\([^;]*<=\s*1\b", mb):
            warns.append(f"WEAK_UPPER_ONLY_ASSERT: {t['name']} main() asserts `<= 1` (which permits 0 / leaked cleanup); assert exact count (`== 1` or conservation)")

print(f"=== PATCH PROOF AUDIT: {os.path.relpath(diff_path, top)} ===")
print(f"Targets ({len(tdata)}): " + ", ".join(t["name"] for t in tdata))
print(f"Patch .c files ({len(patch_sys_c)}): {', '.join(patch_sys_c) if patch_sys_c else '(none)'} | Code hunks: {code_hunk_count} | Forward mutants: {len(forward_muts)}")
for f in fails:
    print(f"  [FAIL] {f}")
for w in warns:
    print(f"  [WARN] {w}")

if fails:
    print("VERDICT: FAIL (proof is incomplete or structurally unsound for full patch credit)")
    sys.exit(1)
elif warns:
    print("VERDICT: PASS_WITH_WARNINGS (verify warnings above with single-hunk & over-correction mutants)")
    sys.exit(0)
else:
    print("VERDICT: FULL_STRUCTURAL_PASS")
    sys.exit(0)
PY
