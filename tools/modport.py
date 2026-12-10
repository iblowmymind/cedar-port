#!/usr/bin/env python3
"""
modport.py - ahead-of-time translation of PCR loadable modules (SPARC ELF or
SunOS a.out relocatables) into native shared objects that the runtime registers when GlobalView loads them.

  modport.py one ELF-FILE OFFSET SIZE OUT.so      translate one image (used by the runtime)
  modport.py scan [--cache DIR] PATH...            translate every relocatable found in the
                                                   files/directories (newAppls containers, the
                                                   NS volume's loader files, ...)

Cache key (also computed by runtime/rt_modules.c): FNV-1a 64 of the ELF image bytes and
their length, "<16 hex>-<hex length>.so".
"""
import os, sys, struct, subprocess, tempfile, shutil, time, concurrent.futures

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
SPARC2C = os.path.join(REPO, 'translator', 'sparc2c.py')
RT = os.path.join(REPO, 'runtime')
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, 'translator'))
import hostcc
import aout2elf
DEFAULT_CACHE = '/opt/XSoft/GVX/native'
CC = os.environ.get('CC') or shutil.which('clang') or 'gcc'


def fnv64(b):
    h = 0xcbf29ce484222325
    for c in b:
        h ^= c
        h = (h * 0x100000001b3) & 0xffffffffffffffff
    return h


try:   # the pure-Python loop is slow for megabyte modules; use numpy-free C via ctypes if possible
    import ctypes, ctypes.util

    def fnv64(b, _p=[None]):  # noqa: F811
        if _p[0] is None:
            src = ('#include <stdint.h>\n#include <stddef.h>\nuint64_t fnv(const uint8_t*p,size_t n){uint64_t h=0xcbf29ce484222325ull;'
                   'for(size_t i=0;i<n;i++){h^=p[i];h*=0x100000001b3ull;}return h;}\n')
            d = tempfile.mkdtemp()
            open(os.path.join(d, 'f.c'), 'w').write(src)
            subprocess.run([CC, '-O2', '-fPIC'] + hostcc.module_ldflags() + ['-o', os.path.join(d, 'f.so'), os.path.join(d, 'f.c')], check=True)
            lib = ctypes.CDLL(os.path.join(d, 'f.so'))
            lib.fnv.restype = ctypes.c_uint64
            lib.fnv.argtypes = [ctypes.c_char_p, ctypes.c_size_t]
            _p[0] = lib
        return _p[0].fnv(bytes(b), len(b))
except Exception:
    pass


def elf_extent(d):
    if len(d) < 52 or d[:4] != b'\x7fELF':
        return 0
    shoff, = struct.unpack('>I', d[32:36])
    shentsize, shnum = struct.unpack('>HH', d[46:50])
    end = shoff + shentsize * shnum
    if end > len(d):
        return 0
    for i in range(shnum):
        o = shoff + i * shentsize
        typ, = struct.unpack('>I', d[o + 4:o + 8])
        if typ == 8:
            continue
        off, sz = struct.unpack('>II', d[o + 16:o + 24])
        if end < off + sz <= len(d):
            end = off + sz
    return end


def key_of(img):
    return f'{fnv64(img):016x}-{len(img):x}'


def translation_image(img):
    """Image passed to sparc2c; SunOS a.out modules are first converted to ELF."""
    return aout2elf.convert(img) if aout2elf.is_aout(img) else img


def build(img, out, name='module'):
    """Translate one relocatable image and link OUT (atomically)."""
    img = translation_image(img)
    # a work directory named after the image: the same compile commands every time (a
    # compiler cache keys on them); one already in use (the same module translated
    # concurrently, or left by a crash) gives way to a private one
    work = os.path.join(tempfile.gettempdir(), f'modport-{key_of(img)}')
    try:
        os.mkdir(work)
    except OSError:
        work = tempfile.mkdtemp(prefix='modport-')
    try:
        elf = os.path.join(work, os.path.basename(name).replace('/', '_') or 'module.o')
        open(elf, 'wb').write(img)
        gen = os.path.join(work, 'gen')
        r = subprocess.run([sys.executable, '-I', SPARC2C, '--object', elf, gen, '--max-per-file', '20000'],
                           capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(r.stdout + r.stderr)
        srcs = sorted(f for f in os.listdir(gen) if f.endswith('.c'))
        def compile_one(c):
            o = os.path.join(work, c[:-2] + '.o')
            r = subprocess.run(hostcc.launcher() + [CC, '-O2', '-g0', '-fPIC', '-fvisibility=hidden', '-fno-strict-aliasing', '-fwrapv',
                                '-w', '-fno-stack-protector', '-fomit-frame-pointer', '-I', RT, '-I', gen,
                                '-c', os.path.join(gen, c), '-o', o], capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError(r.stdout + r.stderr)
            return o
        jobs = int(os.environ.get('MODPORT_JOBS', str(min(4, os.cpu_count() or 1))))
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as ex:
            objs = list(ex.map(compile_one, srcs))
        tmp = out + f'.tmp{os.getpid()}'
        r = subprocess.run([CC] + hostcc.module_ldflags() + ['-o', tmp] + objs, capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(r.stdout + r.stderr)
        os.chmod(tmp, 0o755)
        os.replace(tmp, out)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def find_images(path):
    """Yield (path, offset, bytes) for every SPARC relocatable in a file."""
    d = open(path, 'rb').read()
    if aout2elf.is_aout(d):
        yield path, 0, d
        return
    i = 0
    while True:
        i = d.find(b'\x7fELF\x01\x02\x01', i)
        if i < 0:
            return
        h = d[i:i + 52]
        if len(h) == 52:
            etype, emach = struct.unpack('>HH', h[16:20])
            if etype == 1 and emach == 2:
                n = elf_extent(d[i:])
                if n:
                    yield path, i, d[i:i + n]
                    i += n
                    continue
        i += 4


def cmd_one(argv):
    path, off, size, out = argv[0], int(argv[1]), int(argv[2]), argv[3]
    with open(path, 'rb') as f:
        f.seek(off)
        d = f.read(size)
    n = len(d) if aout2elf.is_aout(d) else elf_extent(d)
    img = d[:n]
    os.makedirs(os.path.dirname(out), exist_ok=True)
    build(img, out, os.path.basename(path))


def cmd_scan(argv):
    cache = DEFAULT_CACHE
    if argv and argv[0] == '--cache':
        cache = argv[1]
        argv = argv[2:]
    os.makedirs(cache, exist_ok=True)
    todo = {}
    for p in argv:
        files = [p] if os.path.isfile(p) else [os.path.join(dp, f) for dp, _, fs in os.walk(p) for f in fs]
        for f in files:
            if os.path.islink(f) or os.path.getsize(f) < 64:
                continue
            for path, off, img in find_images(f):
                k = key_of(img)
                if k not in todo:
                    todo[k] = (path, off, img)
    need = {k: v for k, v in todo.items() if not os.path.exists(os.path.join(cache, k + '.so'))}
    print(f'{len(todo)} distinct modules, {len(need)} to translate into {cache}', flush=True)
    t0 = time.time()
    fails = 0

    def one(item):
        k, (path, off, img) = item
        t = time.time()
        try:
            build(img, os.path.join(cache, k + '.so'), os.path.basename(path))
            return f'  {k} {os.path.basename(path)}@{off:#x} ({len(img)} bytes) {time.time() - t:.1f}s'
        except Exception as e:
            return f'!! {k} {path}@{off:#x}: {str(e)[:2000]}'
    scan_jobs = int(os.environ.get('MODPORT_SCAN_JOBS', str(max(1, (os.cpu_count() or 2) // 2))))
    with concurrent.futures.ThreadPoolExecutor(max(1, scan_jobs)) as ex:
        for line in ex.map(one, sorted(need.items(), key=lambda kv: -len(kv[1][2]))):
            print(line, flush=True)
            fails += line.startswith('!!')
    print(f'done in {time.time() - t0:.0f}s, {fails} failures')
    return 1 if fails else 0


if __name__ == '__main__':
    if len(sys.argv) >= 2 and sys.argv[1] == 'one':
        cmd_one(sys.argv[2:])
    elif len(sys.argv) >= 2 and sys.argv[1] == 'scan':
        sys.exit(cmd_scan(sys.argv[2:]))
    else:
        print(__doc__)
        sys.exit(2)
