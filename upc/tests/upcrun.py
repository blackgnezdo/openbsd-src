#!/usr/bin/env python3
"""Run a UPC test suite in a KASAN guest on home.

usage: upcrun.py [options] KERN SUITE LOG

  KERN   directory on home holding bsd and bsd.gdb, or a bare name meaning
         ~/upck/kern/NAME (A = KASAN+option UPC, B = KASAN, UPC patch without
         the option, C = stock KASAN, AW = A with WITNESS)
  SUITE  guest script in suites/ (run from rc.firsttime as root)
  LOG    local file for the console; LOG.live fills as the run goes

options:
  --guest PATH   guest OS image on home (default ~/upck/guest.raw, private)
  --mem SIZE     guest memory (default 2G; e.g. 768M for the small-RAM VM)
  --cpus N       vCPUs (default 4)
  --disk MB      test disk sd1 (default 2048, fresh zeros every run)
  --disk2 MB     also attach sd2 of MB megabytes
  --reuse-disk   keep sd1/sd2 from the previous run (for verify phases)
  --env K=V      exported to the suite (repeatable)
  --timeout S    boot timeout (default 3600)
  --kill-on RE   hard-stop the VM (vmctl stop -f) when RE shows on the
                 console, then run --phase2 SUITE on the same disks
  --phase2 SUITE second boot, normally the verify half of a crash test
  --no-fsck      skip the host fsck_ffs -fn of sd1a
  --keep         copy sd1 to ~/upck/disks/<LOG basename>.raw afterwards

Every suite prints "UPC <time> ..." lines and ends with "UPC END rc=N".
Exit 0 only when every phase reports rc=0, no fault shows, and the host's
fsck_ffs finds the test filesystem clean.
"""
import argparse
import os
import re
import shlex
import subprocess
import sys
import time

sys.path.insert(0, "/home/claude/kasan-triage")
from kasan import console, kernel, remote, vm  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
E2 = "/home/claude/e2fstest"
HOME_DIR = "$HOME/upck"
DISK = HOME_DIR + "/disks/test.raw"
DISK2 = HOME_DIR + "/disks/test2.raw"
END = re.compile(r"UPC (?:\S+ )?END rc=(\S+)")
# a kernel panic, not a test's own "panic:3", "RUN panic:" or "INFO panic:"
PANIC = r"(?<!INFO )(?<!RUN )panic:(?!\d)"
MARKERS = r"UPC \S* ?END rc=\S+|" + PANIC + r"|Stopped at|ddb\{?\d*\}?>|login:"
FAULT_RE = re.compile(r"UPCRUN HANG|Stopped at|ddb\{|uvm_fault\(|KASAN: |" + PANIC + r"|witness:|lock order reversal")
# --lor-ok: a witness report alone does not fail the run (with WITNESS_WATCH=2)
FAULT_NOLOR_RE = re.compile(r"UPCRUN HANG|Stopped at|ddb\{|uvm_fault\(|KASAN: |" + PANIC)


def sync_tree():
    """fsx/fsstress from e2fstest (built on home), our suites and progs."""
    sys.path.insert(0, E2)
    import e2run
    e2run.sync_tree()
    tar = subprocess.Popen(["tar", "-C", HERE, "-cf", "-", "suites", "progs", "swapfill"],
                           stdout=subprocess.PIPE)
    subprocess.run(remote.ssh_argv(
        f"rm -rf {HOME_DIR}/t && mkdir -p {HOME_DIR}/disks {HOME_DIR}/t && "
        f"tar -C {HOME_DIR}/t -xf -"), stdin=tar.stdout, check=True)
    tar.wait()


def live_spawn(path):
    live = open(path, "a", buffering=1)
    base = vm._spawn_class

    def spawn_class():
        cls = base()

        class Live(cls):
            def __init__(self, *a, **kw):
                super().__init__(*a, **kw)
                self.logfile_read = live
        return Live
    vm._spawn_class = spawn_class


def stage_script(suite, env, kern=""):
    return f"""
doas rm -rf /mnt/root/upc
doas mkdir -p /mnt/root/upc
doas cp $HOME/e2fstest/tools/fsx $HOME/e2fstest/tools/fsstress /mnt/root/upc/
doas cp {HOME_DIR}/t/suites/*.sh /mnt/root/upc/
doas cp -R {HOME_DIR}/t/progs /mnt/root/upc/progs
doas cp -R {HOME_DIR}/t/swapfill /mnt/root/upc/swapfill
if [ -d {kern}/extra ]; then doas cp -R {kern}/extra /mnt/root/upc/extra; fi
printf '%s' {shlex.quote(env)} | doas tee /mnt/root/upc/env >/dev/null
echo 'sh /root/upc/{suite}.sh' | doas tee /mnt/etc/rc.firsttime >/dev/null
doas grep -q '^ddb.console=1' /mnt/etc/sysctl.conf 2>/dev/null || echo ddb.console=1 | doas tee -a /mnt/etc/sysctl.conf >/dev/null
doas grep -q '^kern.allowkmem=1' /mnt/etc/sysctl.conf 2>/dev/null || echo kern.allowkmem=1 | doas tee -a /mnt/etc/sysctl.conf >/dev/null
"""


HANG_CMDS = ["show panic", "ps", "show all locks", "show uvmexp", "show bcstats", "trace",
             "mach ddbcpu 1", "trace", "mach ddbcpu 2", "trace",
             "mach ddbcpu 3", "trace"]


STALL_CMDS = ["ps", "ps /o", "show uvmexp", "trace", "mach ddbcpu 1", "trace",
              "mach ddbcpu 2", "trace", "mach ddbcpu 3", "trace",
              "mach ddbcpu 0"]
# the suite finished (the stall capture itself prints ddb prompts, so not MARKERS)
SUITE_END_RE = re.compile(r"UPC \S* ?END rc=\S+|login:")
# K5: the HAMMER2 sampler (h2 ctr/wq, every H2_SAMPLE s) counts too: under
# swap-off pressure the out-of-swap killer may take the ps sampler, which
# left only the 30 s hb loop against a 30 s stall limit (K4 AH4i)
HB_RE = re.compile(r"UPC \d\d:\d\d:\d\d (hb|ps|h2) ")
# a --stall-ddb capture that the guest survived: its ddb prompts and
# traces are not a fault (a stall that never continues ends as UPCRUN
# HANG).  The guest may keep running while the capture waits for ddb (K4
# AH4i: 3 min), so console lines in the block are still checked.
STALL_BLOCK_RE = re.compile(r"==== UPCRUN STALL (\d+): ([^=]*?), ddb then continue ====.*?"
                            r"==== UPCRUN STALL \1: continued ====", re.S)
DDB_LINE_RE = re.compile(r"^\s*(ddb\{|Stopped at|\S+\(.*\) at \S+\+0x|end trace frame|"
                         r"end of kernel|--db_more--)")


def unstall(text):
    """text with the ddb output of continued stall captures removed"""
    return STALL_BLOCK_RE.sub(
        lambda m: "\n".join(l for l in m.group(0).splitlines()
                            if not DDB_LINE_RE.match(l)), text)
WANT_RE = re.compile(r"UPC \d\d:\d\d:\d\d WANTDDB ")


def boot_hang(bdir, timeout, markers, cpus=1, stall=0, stall_max=3):
    """vm.boot, but on a timeout break into ddb (cu ~#, needs
    ddb.console=1) and record ps, uvmexp and each CPU's trace first."""
    import pexpect
    vm.with_image()
    argv = remote.ssh_argv(vm._start(bdir, cpus), tty=True)
    child = vm._spawn_class()(argv[0], argv[1:], encoding="utf-8",
                              codec_errors="replace", timeout=timeout)
    text = []

    def drain(secs):
        deadline, pages = time.time() + secs, 0
        while time.time() < deadline:
            if text and "--db_more--" in text[-1] and pages < 200:
                child.send(" ")
                pages += 1
            try:
                text.append(child.read_nonblocking(65536, timeout=3))
            except (pexpect.TIMEOUT, pexpect.EOF):
                break
    try:
        deadline = time.time() + timeout
        seen_hb, stalls, ended = False, 0, False
        while True:
            left = deadline - time.time()
            wait = min(left, stall) if (stall and seen_hb) else left
            i = child.expect([re.compile(markers), pexpect.TIMEOUT,
                              pexpect.EOF, HB_RE, WANT_RE],
                             searchwindowsize=4096, timeout=max(wait, 1))
            if i == 3:
                text += [child.before, child.after]
                seen_hb = True
                continue
            if i == 4 and not (stall and stalls < stall_max):
                text += [child.before, child.after]
                continue
            if ((i == 1 and stall and seen_hb and time.time() < deadline
                    and stalls < stall_max) or i == 4):
                stalls += 1
                mark = len(text)
                text.append(child.before)
                if i == 4:
                    text.append(child.after)
                    drain(3)
                why = ("guest asked (WANTDDB)" if i == 4 else
                       "no hb/ps line in %ds" % stall)
                text.append("\n==== UPCRUN STALL %d: %s, "
                            "ddb then continue ====\n" % (stalls, why))
                child.send("\r~~#")
                drain(10)
                for c in STALL_CMDS:
                    child.send(c + "\r")
                    drain(15)
                child.send("c\r")
                drain(3)
                text.append("\n==== UPCRUN STALL %d: continued ====\n" % stalls)
                # the suite may have ended while drain() read the console:
                # its END/login marker is then in text, never seen by expect
                if SUITE_END_RE.search("".join(text[mark:])):
                    ended = True
                    break
                continue
            break
        if ended:
            drain(5)
        elif i == 0:
            text += [child.before, child.after, child.buffer]
            child.buffer = ""
            drain(30)
        else:
            text.append(child.before)
            if i == 1:
                text.append("\n==== UPCRUN HANG: no marker in %ds, "
                            "breaking into ddb ====\n" % timeout)
                child.send("\r~~#")
                drain(10)
                for c in HANG_CMDS:
                    child.send(c + "\r")
                    drain(20)
    finally:
        remote.run(f"vmctl stop -f -w {vm.VM} >/dev/null 2>&1", check=False)
        child.close(force=True)
    return "".join(text)


def host_fsck():
    r = remote.run(f"""
doas vnconfig -u vnd2 2>/dev/null
doas vnconfig vnd2 {DISK} || exit 3
if doas disklabel vnd2 2>/dev/null | grep -q '^  a:'; then
    doas fsck_ffs -fn /dev/rvnd2a 2>&1; rc=$?
else
    echo '(no sd1a: nothing to check)'; rc=0
fi
doas vnconfig -u vnd2
exit $rc""", check=False)
    return r.stdout + r.stderr, r.returncode == 0


def main():
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument("kern")
    ap.add_argument("suite")
    ap.add_argument("log")
    ap.add_argument("--guest", default=HOME_DIR + "/guest.raw")
    ap.add_argument("--mem", default="2G")
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--disk", type=int, default=2048)
    ap.add_argument("--disk2", type=int)
    ap.add_argument("--reuse-disk", action="store_true")
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--timeout", type=int, default=3600)
    ap.add_argument("--stall-ddb", type=int, default=0)
    ap.add_argument("--kill-on")
    ap.add_argument("--phase2")
    ap.add_argument("--no-fsck", action="store_true")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--lor-ok", action="store_true")
    a = ap.parse_args()

    kern = a.kern if "/" in a.kern else f"{HOME_DIR}/kern/{a.kern}"
    if not remote.ok(f"test -f {kern}/bsd -a -f {kern}/bsd.gdb"):
        sys.exit(f"no bsd/bsd.gdb in {kern}")
    for s in [a.suite] + ([a.phase2] if a.phase2 else []):
        if not os.path.exists(os.path.join(HERE, "suites", s + ".sh")):
            sys.exit(f"no suite suites/{s}.sh")
    if not re.fullmatch(r"\d+[MG]", a.mem):
        sys.exit("bad --mem")
    for kv in a.env:
        if not re.fullmatch(r"[A-Z_][A-Z0-9_]*=[-\w.,/:= ]*", kv):
            sys.exit(f"bad --env {kv!r}")
    env = "".join(f"export {kv.split('=', 1)[0]}={shlex.quote(kv.split('=', 1)[1])}\n"
                  for kv in a.env)
    env += f"export UPC_KERN={shlex.quote(os.path.basename(kern))}\n"

    sync_tree()
    mkdisk = ""
    if not a.reuse_disk:
        mkdisk = (f"rm -f {DISK} && dd if=/dev/zero of={DISK} bs=1m count=0 "
                  f"seek={a.disk} 2>/dev/null")
        if a.disk2:
            mkdisk += (f" && rm -f {DISK2} && dd if=/dev/zero of={DISK2} bs=1m "
                       f"count=0 seek={a.disk2} 2>/dev/null")

    vm.IMAGE = a.guest

    def start(bdir, cpus):
        return (f"vmctl start -c -t kasan -b {bdir}/bsd -d raw:{a.guest} "
                f"-d raw:{DISK} " + (f"-d raw:{DISK2} " if a.disk2 else "") +
                f"-m {a.mem} -p {cpus} -L {vm.VM}")
    vm._start = start
    open(a.log + ".live", "w").close()
    live_spawn(a.log + ".live")

    phases = [(a.suite, a.kill_on)] + ([(a.phase2, None)] if a.phase2 else [])
    outs = []
    with vm.lock():
        if mkdisk:
            remote.run(mkdisk)
        for suite, kill in phases:
            if not vm.with_image(stage_script(suite, env, kern)):
                sys.exit("staging the guest image failed")
            markers = MARKERS if not kill else f"{kill}|{PANIC}|Stopped at|ddb\\{{?\\d*\\}}?>"
            out = boot_hang(kern, a.timeout, markers, cpus=a.cpus, stall=a.stall_ddb)
            outs.append((suite, out))
            if kill and not re.search(kill, console.clean(out)):
                break
        fsck_out, fsck_ok = ("(skipped)\n", True) if a.no_fsck else host_fsck()
        if a.keep:
            tag = os.path.basename(a.log).rsplit(".", 1)[0]
            remote.run(f"cp {DISK} {HOME_DIR}/disks/{tag}.raw")

    ok = True
    with open(a.log, "w") as f:
        for suite, out in outs:
            f.write(f"\n==== phase {suite} ====\n{out}")
        f.write("\n==== host fsck_ffs -fn ====\n" + fsck_out)
    for i, (suite, out) in enumerate(outs):
        text = console.clean(out)
        killed = i == 0 and a.kill_on
        m = END.search(text)
        rc = m.group(1) if m else None
        stalls = [m.group(2) for m in STALL_BLOCK_RE.finditer(text)]
        fault = (FAULT_NOLOR_RE if a.lor_ok else FAULT_RE).search(unstall(text))
        print(f"== phase {suite}")
        for line in text.splitlines():
            if line.startswith("UPC ") or "FAIL" in line or "KASAN" in line:
                print("  " + line[:300])
        for n, why in enumerate(stalls, 1):
            print(f"  STALL {n} (continued, not a fault): {why}")
        if fault:
            print(f"  FAULT: {fault.group(0)}")
            kernel.report_fault(text, f"{kern}/bsd.gdb")
        if killed:
            hit = re.search(a.kill_on, text)
            print(f"  hard stop on {a.kill_on!r}: {'yes' if hit else 'NO (marker never seen)'}")
            ok &= bool(hit) and not fault
        else:
            ok &= rc == "0" and not fault
    if a.phase2 and len(outs) < 2:
        ok = False
    print("\n== host fsck_ffs -fn ==\n" + "\n".join(fsck_out.splitlines()[-15:]))
    ok &= fsck_ok
    print(f"\nUPCRUN STATUS: {'PASS' if ok else 'FAIL'} kern={os.path.basename(kern)} "
          f"suite={a.suite}{'+' + a.phase2 if a.phase2 else ''} "
          f"fsck={'clean' if fsck_ok else 'DIRTY'} log={a.log}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
