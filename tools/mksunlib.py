#!/usr/bin/env python3
"""
mksunlib.py OUTDIR - the few Solaris static-library members GlobalView's modules need.

PCR's incremental loader resolves a module's undefined symbols that GVXPackage does not
define from the system archives, member by member ("searching for X in library ...":
/lib/libc.a, then /usr/lib/libm.a).  Linux has no SPARC archives, and of all the modules
in the NS volume only Imaging Basics needs one: __huge_val (HUGE_VAL) and __rint from
libm.  This writes OUTDIR/libm.a with one SPARC ELF relocatable member providing both, and
an OUTDIR/libc.a with no members; the runtime opens these for the Solaris paths (see
rt_path in runtime/sol_syscall.c).  The member is translated like any other module.

  __rint(double x): round to an integer in the current (nearest) rounding mode:
      |x| >= 2^52 or NaN: x;  otherwise copysign((|x| + 2^52) - 2^52, x)
  __huge_val: the double +Inf
"""
import os, struct, sys, time


def st(rd, rs1, simm, op3=0x04):      # st/ld family, [rs1 + simm]
    return (3 << 30) | (rd << 25) | (op3 << 19) | (rs1 << 14) | (1 << 13) | (simm & 0x1fff)


def ldf(fd, rs1, simm):
    return st(fd, rs1, simm, 0x20)


def fpop1(opf, rd, rs1, rs2):
    return (2 << 30) | (rd << 25) | (0x34 << 19) | (rs1 << 14) | (opf << 5) | rs2


def fpop2(opf, rs1, rs2):
    return (2 << 30) | (0x35 << 19) | (rs1 << 14) | (opf << 5) | rs2


def branch(op2, cond, disp):
    return (op2 << 22) | (cond << 25) | (disp & 0x3fffff)


G0, O0, O1, O2, SP, O7 = 0, 8, 9, 10, 14, 15
NOP = 0x01000000
rint = [
    st(O0, SP, 68), st(O1, SP, 72),                 # x -> %f0:%f1 through the arg area
    ldf(0, SP, 68), ldf(1, SP, 72),
    (O2 << 25) | (4 << 22) | (0x43300000 >> 10),    # sethi %hi(0x43300000), %o2  (2^52)
    st(O2, SP, 68), st(G0, SP, 72),
    ldf(2, SP, 68), ldf(3, SP, 72),                 # 2^52 -> %f2:%f3
    fpop1(0x09, 4, 0, 0), fpop1(0x01, 5, 0, 1),     # fabss %f0,%f4; fmovs %f1,%f5
    fpop2(0x52, 4, 2), NOP,                         # fcmpd %f4,%f2
    branch(6, 11, 23 - 13), NOP,                    # fbge done (|x| >= 2^52)
    fpop1(0x42, 4, 4, 2), fpop1(0x46, 4, 4, 2),     # faddd, fsubd
    (2 << 30) | (0x12 << 19) | O0,                  # orcc %g0,%o0,%g0 (sign of x)
    branch(2, 11, 21 - 18), NOP,                    # bge positive
    fpop1(0x05, 4, 0, 4),                           # fnegs %f4,%f4
    fpop1(0x01, 0, 0, 4), fpop1(0x01, 1, 0, 5),     # positive: result -> %f0:%f1
    (2 << 30) | (0x38 << 19) | (O7 << 14) | (1 << 13) | 8, NOP,   # done: retl; nop
]


def elf_object():
    text = b''.join(struct.pack('>I', w) for w in rint)
    data = struct.pack('>II', 0x7ff00000, 0)
    strtab = b'\0__rint\0__huge_val\0'
    shstr = b'\0.text\0.data\0.symtab\0.strtab\0.shstrtab\0'
    def sym(name, value, size, info, shndx):
        return struct.pack('>IIIBBH', name, value, size, info, 0, shndx)
    symtab = sym(0, 0, 0, 0, 0) + sym(1, 0, len(text), 0x12, 1) + sym(8, 0, 8, 0x11, 2)
    body = bytearray(52)
    offs = {}
    for name, blob in (('text', text), ('data', data), ('symtab', symtab), ('strtab', strtab), ('shstr', shstr)):
        while len(body) % 8:
            body.append(0)
        offs[name] = len(body)
        body += blob
    while len(body) % 4:
        body.append(0)
    shoff = len(body)
    def sh(name, typ, flags, off, size, link=0, info=0, align=1, entsize=0):
        return struct.pack('>10I', name, typ, flags, 0, off, size, link, info, align, entsize)
    body += sh(0, 0, 0, 0, 0)
    body += sh(1, 1, 6, offs['text'], len(text), align=4)
    body += sh(7, 1, 3, offs['data'], len(data), align=8)
    body += sh(13, 2, 0, offs['symtab'], len(symtab), link=4, info=1, align=4, entsize=16)
    body += sh(21, 3, 0, offs['strtab'], len(strtab))
    body += sh(29, 3, 0, offs['shstr'], len(shstr))
    hdr = b'\x7fELF\x01\x02\x01' + b'\0' * 9 + struct.pack('>HHIIIIIHHHHHH', 1, 2, 1, 0, 0, shoff, 0, 52, 0, 0, 40, 6, 5)
    body[:52] = hdr
    return bytes(body)


def ar_header(name, size):
    h = b'%-16s%-12d%-6d%-6d%-8o%-10d`\n' % (name.encode(), int(time.time()), 0, 0, 0o644, size)
    assert len(h) == 60
    return h


def archive(members):
    """SVR4 archive with a "/" symbol directory (big-endian offsets), as Solaris ar writes"""
    syms = [(s, i) for i, (_, _, ss) in enumerate(members) for s in ss]
    names = b''.join(s.encode() + b'\0' for s, _ in syms)
    dirsize = 4 + 4 * len(syms) + len(names)
    pos = 8 + 60 + dirsize + (dirsize & 1)
    offsets = []
    for name, blob, _ in members:
        offsets.append(pos)
        pos += 60 + len(blob) + (len(blob) & 1)
    out = bytearray(b'!<arch>\n')
    out += ar_header('/', dirsize) + struct.pack('>I', len(syms))
    out += b''.join(struct.pack('>I', offsets[i]) for _, i in syms) + names
    if dirsize & 1:
        out += b'\n'
    for name, blob, _ in members:
        out += ar_header(name + '/', len(blob)) + blob
        if len(blob) & 1:
            out += b'\n'
    return bytes(out)


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'libm.a'), 'wb') as f:
        f.write(archive([('rint.o', elf_object(), ['__rint', '__huge_val'])]))
    with open(os.path.join(out, 'libc.a'), 'wb') as f:
        f.write(b'!<arch>\n' + ar_header('/', 4) + struct.pack('>I', 0))
    print(f'{out}/libm.a (__rint, __huge_val), {out}/libc.a (no members)')


if __name__ == '__main__':
    main()
