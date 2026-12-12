#!/usr/bin/env python3
"""Install the UPC tree's kernel headers into the private guest image and
copy the userland pieces the suites build in the guest (libkvm, libfuse, top,
vmstat, systat, pstat, regress/sys) to its /usr/src.  Run once per tree.
usage: stage-image.py [SRC on home, default ~/upck/src] [IMAGE]"""
import sys
sys.path.insert(0, "/home/claude/kasan-triage")
from kasan import vm  # noqa: E402

src = sys.argv[1] if len(sys.argv) > 1 else "$HOME/upck/src"
vm.IMAGE = sys.argv[2] if len(sys.argv) > 2 else "$HOME/upck/guest.raw"
LDIRS = "crypto ddb dev isofs miscfs msdosfs net netinet netinet6 netmpls net80211 nfs ntfs scsi sys ufs uvm"
script = f"""
cd {src}/sys
doas pax -rw -pe -L $(find {LDIRS} -follow -type f -name '*.h' '!' '(' -path 'dev/microcode/*' -or -path 'dev/pci/drm/*' ')' -print) /mnt/usr/include
doas rm -rf /mnt/usr/include/amd64
doas mkdir -p /mnt/usr/include/amd64
doas cp -p arch/amd64/include/*.h /mnt/usr/include/amd64/
cd {src}
doas rm -rf /mnt/usr/src
doas mkdir -p /mnt/usr/src
tar -cf - lib/libkvm lib/libfuse sys/ufs sys/sys sys/uvm sys/conf/newvers.sh usr.bin/top usr.bin/vmstat usr.bin/systat usr.sbin/pstat sbin/pfctl usr.bin/Makefile.inc usr.sbin/Makefile.inc regress/Makefile regress/sys | doas tar -C /mnt/usr/src -xpf -
(cd {src} && git log -1 --format='%H %s') | doas tee /mnt/usr/src/UPC-TREE >/dev/null
doas df -h /mnt | tail -1
"""
with vm.lock():
    ok = vm.with_image(script)
print("staged" if ok else "STAGING FAILED")
sys.exit(0 if ok else 1)
