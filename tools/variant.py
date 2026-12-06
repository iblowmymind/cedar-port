#!/usr/bin/env python3
"""
variant.py - install variants for prebuilt releases.

A release is built once, with every choice that costs translation time turned on (Shared
Document Services installed).  The other choice is shipped as a delta: the files in which the
Xerox installer's result differs.  install.sh applies it to the unpacked install.

  variant.py make BASE VARIANT OUT.tar   BASE and VARIANT: two install roots made by the
                                          installer (before translation); OUT holds the files
                                          of VARIANT that differ from BASE and the list of
                                          BASE's files that VARIANT does not have
  variant.py apply ROOT DELTA.tar        make ROOT (a finished install made from BASE) into
                                          the variant

The differing SPARC programs of VARIANT are translated (tools/port.py --only, in VARIANT)
and its XNS drivers are translated into VARIANT's module cache (tools/build_xnskernel.py),
so the delta carries native code; the SPARC originals go with them (.sparc-originals).
"""
import io, json, os, shutil, subprocess, sys, tarfile

HERE = os.path.dirname(os.path.abspath(__file__))

SKIP = {'mockinstall.log', 'cdrom'}   # logs and the CD link are not part of a variant


def walk(root):
    out = {}
    for d, dns, fns in os.walk(root):
        rel = os.path.relpath(d, root)
        if rel == '.':
            dns[:] = [n for n in dns if n not in SKIP]
        for n in dns + fns:
            p = os.path.join(d, n)
            r = os.path.normpath(os.path.join(rel, n))
            if r in SKIP:
                continue
            if os.path.islink(p):
                out[r] = ('l', os.readlink(p))
            elif os.path.isdir(p):
                out[r] = ('d', None)
            else:
                out[r] = ('f', p)
    return out


def same_file(a, b):
    if os.path.getsize(a) != os.path.getsize(b):
        return False
    with open(a, 'rb') as fa, open(b, 'rb') as fb:
        while True:
            x, y = fa.read(1 << 16), fb.read(1 << 16)
            if x != y:
                return False
            if not x:
                return True


def is_sparc_exec(p):
    try:
        with open(p, 'rb') as f:
            h = f.read(20)
    except OSError:
        return False
    return len(h) == 20 and h[:4] == b'\x7fELF' and h[16:18] == b'\x00\x02' and h[18:20] == b'\x00\x02'


def diff(base, var):
    b, v = walk(base), walk(var)
    remove = sorted((r for r in b if r not in v), key=lambda r: -r.count('/'))
    changed = []
    for r, (k, x) in sorted(v.items()):
        if r in b and b[r][0] == k and (k == 'd' or (k == 'l' and b[r][1] == x) or (k == 'f' and same_file(b[r][1], x))):
            continue
        changed.append(r)
    return remove, changed


def make(base, var, out):
    remove, changed = diff(base, var)
    var = os.path.abspath(var)
    progs = [r for r in changed if os.path.isfile(os.path.join(var, r)) and is_sparc_exec(os.path.join(var, r))]
    extra = []
    if progs:
        print('translating the programs of the variant:', ' '.join(progs), flush=True)
        subprocess.run([sys.executable, os.path.join(HERE, 'port.py'), '--root', var, '--build',
                        var + '.port', '--only'] + progs, check=True)
        extra += [os.path.join('.sparc-originals', r) for r in progs]
    if any(r.startswith('kernel/drv/') for r in changed):
        print('translating the XNS drivers of the variant', flush=True)
        nat = os.path.join(var, 'opt/XSoft/GVX/native')
        os.makedirs(nat, exist_ok=True)
        subprocess.run([sys.executable, os.path.join(HERE, 'build_xnskernel.py'), '--root', var,
                        '--out', var + '.xnskernel'], check=True)
        extra += [os.path.join('opt/XSoft/GVX/native', n) for n in sorted(os.listdir(nat)) if n.endswith('.so')]
    for r in progs:
        if is_sparc_exec(os.path.join(var, r)):
            sys.exit(f'variant.py: {r} was not translated')
    with tarfile.open(out, 'w') as t:
        man = json.dumps({'remove': remove, 'changed': changed + extra}, indent=1).encode()
        ti = tarfile.TarInfo('.variant.json'); ti.size = len(man)
        t.addfile(ti, io.BytesIO(man))
        for r in changed + extra:
            t.add(os.path.join(var, r), arcname=r, recursive=False)
    print(f'{out}: {len(changed)} files differ ({len(progs)} programs), {len(extra)} translations, {len(remove)} removed')


def apply(root, delta):
    with tarfile.open(delta) as t:
        man = json.load(t.extractfile('.variant.json'))
        for r in man['remove']:
            p = os.path.join(root, r)
            if os.path.islink(p) or os.path.isfile(p):
                os.unlink(p)
            elif os.path.isdir(p):
                shutil.rmtree(p, ignore_errors=True)
        for m in t.getmembers():
            if m.name == '.variant.json':
                continue
            p = os.path.join(root, m.name)
            if (os.path.islink(p) or os.path.isfile(p)) and not m.isdir():
                os.unlink(p)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            t.extract(m, root, **({'filter': 'tar'} if hasattr(tarfile, 'tar_filter') else {}))
            if m.isfile():
                os.chmod(p, (m.mode | 0o200) & 0o7777)
    print(f'variant applied: {len(man["changed"])} files replaced, {len(man["remove"])} removed')


if __name__ == '__main__':
    if len(sys.argv) == 5 and sys.argv[1] == 'make':
        make(*sys.argv[2:])
    elif len(sys.argv) == 4 and sys.argv[1] == 'apply':
        apply(*sys.argv[2:])
    else:
        sys.exit(__doc__)
