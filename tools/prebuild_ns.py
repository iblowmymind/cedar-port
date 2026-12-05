#!/usr/bin/env python3
"""
prebuild_ns.py ROOT [--jobs N] - translate the SPARC programs GlobalView keeps inside its NS
volume (helpers applications start, such as the font rasterizer) ahead of time.

tools/sparcexec translates such a program the first time it runs and caches the result as
<native>/exec-<sha1 of the file>; this fills that cache, so an install needs no compiler
when GlobalView starts them.  The programs are found inside the applications waiting in
newAppls (GlobalView copies them into the NS volume the first time it starts: the NS file is
the embedded program, byte for byte) and in the NS volume, if there is one.
"""
import argparse, concurrent.futures, hashlib, os, struct, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from modport import elf_extent
BUILD_PY = os.path.join(os.path.dirname(HERE), 'translator', 'build.py')


def is_sparc_exec(p):
    try:
        with open(p, 'rb') as f:
            h = f.read(20)
    except OSError:
        return False
    return len(h) == 20 and h[:4] == b'\x7fELF' and h[4] == 1 and h[5] == 2 and h[16:18] == b'\x00\x02' and h[18:20] == b'\x00\x02'


def embedded_execs(p):
    """The SPARC executables in a file: the file itself, or programs inside an application."""
    try:
        d = open(p, 'rb').read()
    except OSError:
        return
    i = 0
    while True:
        i = d.find(b'\x7fELF\x01\x02\x01', i)
        if i < 0:
            return
        if len(d) - i >= 52 and struct.unpack('>HH', d[i + 16:i + 20]) == (2, 2):
            n = elf_extent(d[i:])
            if n:
                yield d[i:i + n]
                i += n
                continue
        i += 4


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('root')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2))
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    native = os.path.join(root, 'opt/XSoft/GVX/native')
    todo = {}
    gvx = os.path.join(root, 'opt/XSoft/GVX')
    for top in ('system/ns', 'newAppls'):
        for d, _, fs in os.walk(os.path.join(gvx, top)):
            for f in fs:
                p = os.path.join(d, f)
                if os.path.islink(p):
                    continue
                for img in embedded_execs(p):
                    k = hashlib.sha1(img).hexdigest()
                    if not os.path.exists(os.path.join(native, 'exec-' + k)):
                        todo.setdefault(k, img)
    print(f'{len(todo)} SPARC programs for the NS volume to translate', flush=True)

    def one(item):
        k, img = item
        exe = os.path.join(native, 'exec-' + k)
        work = os.path.join(native, 'build-' + k)
        os.makedirs(work, exist_ok=True)
        src = os.path.join(work, 'program')
        open(src, 'wb').write(img)
        r = subprocess.run([sys.executable, BUILD_PY, src, exe + '.tmp', '--work', work, '--jobs', '2'],
                           capture_output=True, text=True)
        subprocess.run(['rm', '-rf', work])
        if r.returncode:
            return f'!! exec-{k}: {(r.stdout + r.stderr)[-300:]}'
        os.chmod(exe + '.tmp', 0o755)
        os.replace(exe + '.tmp', exe)
        return f'   exec-{k} ({len(img)} bytes)'

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for line in ex.map(one, sorted(todo.items())):
            print(line, flush=True)


if __name__ == '__main__':
    main()
