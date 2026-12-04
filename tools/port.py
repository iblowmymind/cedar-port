#!/usr/bin/env python3
"""
port.py - replace the SPARC/Solaris executables of a mock-installed GVX tree with
natively built (statically translated) executables for this host.

  port.py --root ROOT --build BUILD [--only NAME ...] [--list]

Each SPARC ELF executable is translated with translator/build.py into BUILD/<relpath>
and installed at its original location with the original mode and ownership.  The
original SPARC file is preserved under ROOT/.sparc-originals/<relpath>.
"""
import argparse, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD_PY = os.path.join(os.path.dirname(HERE), 'translator', 'build.py')


def is_sparc_exec(p):
    try:
        with open(p, 'rb') as f:
            h = f.read(20)
    except OSError:
        return False
    return len(h) == 20 and h[:4] == b'\x7fELF' and h[4] == 1 and h[5] == 2 and h[16:18] == b'\x00\x02' and h[18:20] == b'\x00\x02'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', required=True)
    ap.add_argument('--build', required=True)
    ap.add_argument('--only', nargs='*')
    ap.add_argument('--list', action='store_true')
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    # the original SPARC files: kept inside the install (ROOT/.sparc-originals); trees
    # ported before that keep them beside it (ROOT/../sparc-originals)
    orig_root = os.path.join(root, '.sparc-originals')
    old = os.path.join(os.path.dirname(root), 'sparc-originals')
    if not os.path.isdir(orig_root) and os.path.isdir(old):
        orig_root = old
    todo = []
    for dp, dns, fns in os.walk(root):
        # GlobalView's NS filing system (system/ns) holds its own files, catalogued with
        # their sizes; SPARC programs stored there (helpers that applications copy out and
        # start) stay SPARC and run through the sparcexec binfmt handler
        dns[:] = [d for d in dns if not (os.path.basename(dp) == 'system' and d == 'ns') and d != '.sparc-originals']
        for fn in fns:
            p = os.path.join(dp, fn)
            if os.path.islink(p):
                continue
            rel = os.path.relpath(p, root)
            saved = os.path.join(orig_root, rel)
            src = saved if os.path.exists(saved) else p
            if is_sparc_exec(src):
                if a.only and fn not in a.only and rel not in a.only:
                    continue
                todo.append((rel, src))
    for rel, src in sorted(todo):
        if a.list:
            print(rel)
            continue
        dst = os.path.join(root, rel)
        saved = os.path.join(orig_root, rel)
        st = os.stat(dst)
        if not os.path.exists(saved):
            os.makedirs(os.path.dirname(saved), exist_ok=True)
            shutil.copy2(dst, saved)
        out = os.path.join(os.path.abspath(a.build), rel)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        print(f'== {rel}', flush=True)
        r = subprocess.run([sys.executable, BUILD_PY, saved, out], capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print(f'!! failed to port {rel}')
            continue
        tmp = dst + '.new'
        shutil.copy2(out, tmp)
        try:
            os.chown(tmp, st.st_uid, st.st_gid)
        except PermissionError:
            pass
        os.chmod(tmp, st.st_mode & 0o7777)
        os.replace(tmp, dst)
        print(f'   installed native {rel} (mode {st.st_mode & 0o7777:o})')


if __name__ == '__main__':
    main()
