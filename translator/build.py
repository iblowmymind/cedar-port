#!/usr/bin/env python3
"""
build.py - translate a SPARC/Solaris ELF executable and build the native Linux binary.

  build.py <sparc-elf> <out-binary> [--work DIR] [--jobs N] [--opt -O2]

The original image bytes are linked into the output (data/rodata/text are needed
at their guest addresses); code runs only as translated C.
"""
import argparse, os, subprocess, sys, time, hashlib, concurrent.futures

HERE = os.path.dirname(os.path.abspath(__file__))
RT = os.path.join(os.path.dirname(HERE), 'runtime')
RT_SRC = ['rt_core.c', 'rt_signals.c', 'sol_syscall.c', 'rt_imports.c', 'rt_libc.c', 'rt_modules.c', 'rt_debug.c', 'rt_xnsdev.c', 'rt_tli.c']


def run(cmd):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.stderr.write(' '.join(cmd) + '\n' + r.stdout + r.stderr)
        raise SystemExit(1)
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('elf')
    ap.add_argument('out')
    ap.add_argument('--work')
    ap.add_argument('--jobs', type=int, default=os.cpu_count())
    ap.add_argument('--opt', default='-O2')
    ap.add_argument('--cc', default=os.environ.get('CC', 'clang'))
    ap.add_argument('--max-per-file', type=int, default=20000)
    a = ap.parse_args()
    work = a.work or (a.out + '.build')
    gen = os.path.join(work, 'gen')
    obj = os.path.join(work, 'obj')
    os.makedirs(obj, exist_ok=True)
    t0 = time.time()
    run([sys.executable, '-I', os.path.join(HERE, 'sparc2c.py'), a.elf, gen, '--max-per-file', str(a.max_per_file)])
    print(f'translated in {time.time() - t0:.1f}s')
    with open(os.path.join(gen, 'image.S'), 'w') as f:
        f.write('.section .rodata\n.balign 64\n.globl rt_image\n.globl rt_image_end\nrt_image:\n'
                f'.incbin "{os.path.abspath(a.elf)}"\nrt_image_end:\n.section .note.GNU-stack,"",@progbits\n')
    srcs = sorted(os.path.join(gen, f) for f in os.listdir(gen) if f.endswith('.c') or f.endswith('.S'))
    srcs += [os.path.join(RT, f) for f in RT_SRC]
    cflags = [a.opt, '-g0', '-fno-strict-aliasing', '-fwrapv', '-w', '-I', RT, '-I', gen,
              '-fno-stack-protector', '-fomit-frame-pointer']

    def comp(src):
        o = os.path.join(obj, os.path.basename(src).replace('/', '_') + '.o')
        hdrs = ('cpu.h',) if not src.startswith(RT) else ('cpu.h', 'rt.h')
        deps = [src] + [os.path.join(RT, h) for h in hdrs]
        if not src.startswith(RT) and os.path.exists(os.path.join(gen, 'decls.h')):
            deps.append(os.path.join(gen, 'decls.h'))
        if os.path.exists(o) and all(os.path.getmtime(o) > os.path.getmtime(d) for d in deps):
            return o
        opt = cflags if not src.startswith(RT) else [x if x != a.opt else '-O2' for x in cflags] + ['-Wall', '-Wno-unused']
        run([a.cc] + opt + ['-c', src, '-o', o])
        return o
    t0 = time.time()
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        objs = list(ex.map(comp, srcs))
    print(f'compiled {len(srcs)} files in {time.time() - t0:.1f}s')
    run([a.cc, '-rdynamic', '-o', a.out] + objs + ['-lm', '-lquadmath', '-lX11', '-ldl'] + (['-static-pie'] if False else []))
    print(f'linked {a.out}')


if __name__ == '__main__':
    main()
