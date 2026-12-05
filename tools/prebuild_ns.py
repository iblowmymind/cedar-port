#!/usr/bin/env python3
"""
prebuild_ns.py ROOT [--jobs N] - translate the SPARC programs GlobalView keeps inside its NS
volume (helpers applications start, such as the font rasterizer) ahead of time.

tools/sparcexec translates such a program the first time it runs and caches the result as
<native>/exec-<sha1 of the file>; this fills that cache, so an install needs no compiler
when GlobalView starts them.
"""
import argparse, concurrent.futures, hashlib, os, subprocess, sys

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
    ap.add_argument('root')
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2))
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    native = os.path.join(root, 'opt/XSoft/GVX/native')
    todo = {}
    for d, _, fs in os.walk(os.path.join(root, 'opt/XSoft/GVX/system/ns')):
        for f in fs:
            p = os.path.join(d, f)
            if not os.path.islink(p) and is_sparc_exec(p):
                k = hashlib.sha1(open(p, 'rb').read()).hexdigest()
                if not os.path.exists(os.path.join(native, 'exec-' + k)):
                    todo.setdefault(k, p)
    print(f'{len(todo)} SPARC programs in the NS volume to translate', flush=True)

    def one(item):
        k, p = item
        exe = os.path.join(native, 'exec-' + k)
        work = os.path.join(native, 'build-' + k)
        r = subprocess.run([sys.executable, BUILD_PY, p, exe + '.tmp', '--work', work, '--jobs', '2'],
                           capture_output=True, text=True)
        subprocess.run(['rm', '-rf', work])
        if r.returncode:
            return f'!! {os.path.basename(p)}: {(r.stdout + r.stderr)[-300:]}'
        os.chmod(exe + '.tmp', 0o755)
        os.replace(exe + '.tmp', exe)
        return f'   {os.path.basename(p)} -> exec-{k}'

    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for line in ex.map(one, sorted(todo.items())):
            print(line, flush=True)


if __name__ == '__main__':
    main()
