#!/usr/bin/env python3
"""
build_xnskernel.py - build the xnskernel STREAMS host (runtime + xnskernel/*.c) and
translate the Solaris XNS driver modules it loads.

  build_xnskernel.py --root ROOT [--out PATH]

The binary goes to ROOT/opt/XSoft/GVX/native/xnskernel by default; the drivers are read
from ROOT/kernel/drv (where XIST's installComm.csh puts them) and translated into the
module cache used by the runtime.
"""
import argparse, os, subprocess, sys, concurrent.futures

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
RT = os.path.join(REPO, 'runtime')
XK = os.path.join(REPO, 'xnskernel')
RT_SRC = ['rt_core.c', 'rt_quad.c', 'rt_signals.c', 'sol_syscall.c', 'rt_imports.c', 'rt_libc.c', 'rt_modules.c', 'rt_debug.c', 'rt_xnsdev.c', 'rt_tli.c']
DRIVERS = ['courmux', 'xr', 'pexti', 'pextim_xpe', 'xpe_xr', 'xs_xr', 'xecho_xr', 'nulls']


sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hostcc

def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.stderr.write(' '.join(cmd) + '\n' + r.stdout + r.stderr)
        raise SystemExit(1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', required=True)
    ap.add_argument('--out')
    ap.add_argument('--cc', default=os.environ.get('CC', 'clang'))
    a = ap.parse_args()
    root = os.path.abspath(a.root)
    out = a.out or os.path.join(root, 'opt/XSoft/GVX/native/xnskernel')
    work = os.path.join(os.path.dirname(root), 'build', 'xnskernel')
    os.makedirs(work, exist_ok=True)
    os.makedirs(os.path.dirname(out), exist_ok=True)
    srcs = [os.path.join(RT, f) for f in RT_SRC] + [os.path.join(XK, f) for f in sorted(os.listdir(XK)) if f.endswith('.c')]
    flags = ['-O2', '-g', '-fno-strict-aliasing', '-fwrapv', '-w', '-I', RT, '-I', XK, '-fno-stack-protector'] + hostcc.x11_cflags() + hostcc.mpfr_cflags() + os.environ.get('GVX_CFLAGS', '').split()

    def comp(src):
        o = os.path.join(work, os.path.basename(src) + '.o')
        run(hostcc.launcher() + [a.cc] + flags + ['-c', src, '-o', o])
        return o
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as ex:
        objs = list(ex.map(comp, srcs))
    run([a.cc, '-o', out] + objs + hostcc.exe_ldflags())
    print(f'built {out}')
    # translate the driver modules into the runtime's module cache
    drv = os.path.join(root, 'kernel', 'drv')
    cache = os.path.join(root, 'opt/XSoft/GVX/native')
    r = subprocess.run([sys.executable, os.path.join(HERE, 'modport.py'), 'scan', '--cache', cache]
                       + [os.path.join(drv, d) for d in DRIVERS], capture_output=True, text=True)
    sys.stdout.write(r.stdout[-2000:])
    if r.returncode:
        sys.stderr.write(r.stderr[-4000:])
        raise SystemExit(1)


if __name__ == '__main__':
    main()
