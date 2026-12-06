#!/usr/bin/env python3
"""
relocate.py ROOT - make the host-run scripts of a GlobalView install in ROOT work without
the Solaris directories existing on the host (a relocatable install: macOS, or Linux
without root).

Translated programs see /opt/XSoft, /xws, /usr/openwin ... through the runtime's GVX_ROOT
overlay.  Scripts run by the host's shells (startgvx, gvx, xnsup, the msfilters ...) do not:
their references to those directories are rewritten to ROOT/... .  The original of each
script is rewritten in place; relocating again (the install moved) replaces the old root.
"""
import os
import re
import sys

ROOTS = ['/opt/XSoft', '/XSoft', '/xws', '/online', '/nal', '/wfw', '/usr/openwin', '/usr/local/sunos',
         '/kernel/drv', '/usr/sbin/psrinfo', '/usr/sbin/swap', '/usr/sbin/autopush']
# a root at a token boundary, followed by '/', a delimiter or the end
PAT = re.compile(r'(?:(?<=^)|(?<=[\s;|&(`\'"=:]))(' + '|'.join(re.escape(r) for r in sorted(ROOTS, key=len, reverse=True))
                 + r')(?=[/\s;|&)`\'":]|$)', re.M)
SKIP_DIRS = {'ns', 'logs', 'native', 'printingVol', 'build',
             'desktops', 'XNSfileServers'}   # (user data: never rewritten)


def scripts(root):
    for base in ('opt', 'xws', 'usr'):
        top = os.path.join(root, base)
        for d, dirs, files in os.walk(top):
            dirs[:] = [x for x in dirs if x not in SKIP_DIRS]
            for f in files:
                p = os.path.join(d, f)
                if os.path.islink(p) or not os.path.isfile(p):
                    continue
                try:
                    with open(p, 'rb') as fh:
                        head = fh.read(2)
                except OSError:
                    continue
                if head == b'#!' or f.endswith(('.csh', '.sh', '.awk')):
                    yield p


def relocate(root):
    """Rewrite in place (idempotent: a rewritten path no longer starts a token); a script
    relocated to an earlier root is moved to the new one."""
    root = os.path.abspath(root)
    mark = os.path.join(root, 'opt/XSoft/GVX/native/.relocated-root')
    old = open(mark).read().strip() if os.path.exists(mark) else None
    n = 0
    for p in scripts(root):
        text = open(p, 'rb').read().decode('latin1')
        new = text
        if old and old != root:
            new = re.sub(re.escape(old) + r'(?=' + '|'.join(re.escape(r) for r in ROOTS) + ')', lambda m: root, new)
        new = PAT.sub(lambda m: root + m.group(1), new)
        if new == text:
            continue
        mode = os.stat(p).st_mode & 0o7777
        os.chmod(p, mode | 0o200)          # installed read-only (555) scripts
        with open(p, 'wb') as f:
            f.write(new.encode('latin1'))
        os.chmod(p, mode)
        n += 1
    os.makedirs(os.path.dirname(mark), exist_ok=True)
    with open(mark, 'w') as f:
        f.write(root + '\n')
    return n


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    print(f'relocated {relocate(sys.argv[1])} scripts to {os.path.abspath(sys.argv[1])}')
