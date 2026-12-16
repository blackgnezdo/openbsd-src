#!/usr/bin/env python3
"""stage-image.py plus what the HAMMER2 suites need: sys/hammer2 headers in
/usr/include/hammer2, and sbin/{newfs,mount,fsck}_hammer2, sbin/hammer2,
sbin/sysctl, sbin/mount (getmntopts), sys/hammer2 and sys/lib/libkern in
/usr/src for h2setup.sh.  Run once per tree, after stage-image.py.
usage: stage-image-h2.py [SRC on home, default ~/upck/src] [IMAGE]"""
import sys
sys.path.insert(0, "/home/claude/kasan-triage")
from kasan import vm  # noqa: E402

src = sys.argv[1] if len(sys.argv) > 1 else "$HOME/upck/src"
vm.IMAGE = sys.argv[2] if len(sys.argv) > 2 else "$HOME/upck/guest.raw"
script = f"""
set -e
test -f {src}/sys/hammer2/hammer2.h
cd {src}/sys
doas pax -rw -pe -L $(find hammer2 -follow -type f -name '*.h' -print) /mnt/usr/include
cd {src}
tar -cf - sys/hammer2 sys/lib/libkern sbin/Makefile.inc sbin/mount sbin/sysctl sbin/newfs_hammer2 sbin/mount_hammer2 sbin/fsck_hammer2 sbin/hammer2 | doas tar -C /mnt/usr/src -xpf -
doas ls -d /mnt/usr/include/hammer2 /mnt/usr/src/sbin/hammer2
"""
with vm.lock():
    ok = vm.with_image(script)
print("staged hammer2" if ok else "STAGING FAILED")
sys.exit(0 if ok else 1)
