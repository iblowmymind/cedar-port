#!/usr/bin/env python3
"""isofix.py ISO DIR: finish the extraction of a GlobalView CD image into DIR.

Two things the extractor (bsdtar, 7z) cannot give on its own:

- Names that differ only in case (scsx/StopService and scsx/stopservice, scsx/.Profile
  and scsx/.profile): on a case-insensitive file system (macOS) only one of them
  survives, under one name with the other's data.  The name that sorts last keeps its
  place; the others are written to .gvx-case/NAME beside it (the runtime looks there).
- Recording dates with a time zone offset (the 2.3.3 CD: -7 h).  The File Service
  verifiers (fixval) cover the modification time, and they match the time a Solaris
  system showed for these files, which is the extracted one moved by the offset once
  more.  Files recorded without an offset (the 2.1 CD) are left alone.
"""
import calendar, os, struct, sys

def records(f, lba, size):
    f.seek(lba * 2048)
    d = f.read(size)
    i = 0
    while i < len(d):
        n = d[i]
        if n == 0:
            i = (i // 2048 + 1) * 2048
            continue
        r = d[i:i + n]
        i += n
        if len(r) < 34:
            break
        nl = r[32]
        name = r[33:33 + nl]
        if name in (b'\0', b'\1'):
            continue
        su = r[33 + nl + (1 - nl % 2):]
        rr, more = b'', True
        while su is not None:
            nxt, j = None, 0
            while j + 4 <= len(su) and su[j + 2] >= 4:
                sig, ln = su[j:j + 2], su[j + 2]
                if sig == b'NM':
                    rr += su[j + 5:j + ln]
                elif sig == b'CE':
                    blk, off, cl = (struct.unpack_from('<I', su, j + k)[0] for k in (4, 12, 20))
                    nxt = (blk * 2048 + off, cl)
                j += ln
            su = None
            if nxt:
                f.seek(nxt[0])
                su = f.read(nxt[1])
        if not rr:
            rr = name.split(b';')[0].rstrip(b'.')
        tz = r[24] - 256 if r[24] > 127 else r[24]
        y, mo, dd, h, mi, s = r[18:24]
        t = calendar.timegm((1900 + y, mo or 1, dd or 1, h, mi, s)) - tz * 900
        yield (rr.decode('latin-1'), bool(r[25] & 2), struct.unpack_from('<I', r, 2)[0],
               struct.unpack_from('<I', r, 10)[0], t, tz)

def walk(f, lba, size, rel, top, seen):
    if lba in seen:
        return
    seen.add(lba)
    ents = list(records(f, lba, size))
    d = os.path.join(top, rel)
    if not os.path.isdir(d):
        return
    have = set(os.listdir(d))
    groups = {}
    for e in ents:
        if not e[1]:
            groups.setdefault(e[0].lower(), []).append(e)
    for e in ents:
        name, isdir, ext, sz, t, tz = e
        p = os.path.join(d, name)
        if isdir:
            walk(f, ext, sz, os.path.join(rel, name), top, seen)
            continue
        g = groups[name.lower()]
        if len(g) > 1 and not all(x[0] in have for x in g):
            keep = max(g, key=lambda x: x[0])
            if e is keep:
                for x in g:
                    if x[0] in have and x[0] != name:
                        os.rename(os.path.join(d, x[0]), p + '.gvx-tmp')
                        os.rename(p + '.gvx-tmp', p)
            else:
                mode = os.stat(p).st_mode & 0o7777 if os.path.exists(p) else 0o644
                os.makedirs(os.path.join(d, '.gvx-case'), exist_ok=True)
                p = os.path.join(d, '.gvx-case', name)
            f.seek(ext * 2048)
            data = f.read(sz)
            if len(data) != sz:
                continue    # (the 2.3.3 image on bitsavers is truncated)
            with open(p, 'wb') as o:
                o.write(data)
            if e is not keep:
                os.chmod(p, mode)
            os.utime(p, (t, t))
        if tz and os.path.isfile(p) and not os.path.islink(p):
            os.utime(p, (t - tz * 900, t - tz * 900))

def main():
    iso, top = sys.argv[1:3]
    with open(iso, 'rb') as f:
        f.seek(16 * 2048 + 156)
        root = f.read(34)
        walk(f, struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0], '', top, set())

if __name__ == '__main__':
    main()
