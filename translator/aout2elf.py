#!/usr/bin/env python3
"""Convert a SunOS/SPARC a.out relocatable (as produced by ld -r for Cedar)
into an equivalent big-endian ELF32 relocatable for analysis/translation.

This is not a link-correct object conversion: ELF RELA addends are arranged so
that sparc2c's relocation analysis sees the same target addresses.  Generated
code still reads the final relocated instructions from guest memory at run time.
"""
import struct

AOUT_MAGIC = 0x01030107
N_EXT = 1
N_UNDF = 0
N_ABS = 2
N_TEXT = 4
N_DATA = 6
N_BSS = 8

R32, WDISP30, HI22, LO10 = 3, 7, 9, 12


def is_aout(d):
    return len(d) >= 32 and struct.unpack('>I', d[:4])[0] == AOUT_MAGIC


def _strz(tab, off):
    end = tab.find(b'\0', off)
    return tab[off:end]


def convert(d):
    if not is_aout(d):
        raise ValueError('not a SunOS/SPARC a.out relocatable')
    magic, ts, ds, bs, ss, entry, trs, drs = struct.unpack('>8I', d[:32])
    textoff = 32
    dataoff = textoff + ts
    troff = dataoff + ds
    droff = troff + trs
    symoff = droff + drs
    stroff = symoff + ss
    if stroff + 4 > len(d):
        raise ValueError('truncated a.out')
    text = d[textoff:textoff + ts]
    data = d[dataoff:dataoff + ds]
    strtab = d[stroff:]
    nsyms = ss // 12
    raw = []
    for i in range(nsyms):
        no, typ, other, desc, val = struct.unpack('>IBBHI', d[symoff + i * 12:symoff + i * 12 + 12])
        name = _strz(strtab, no).decode('latin1') if no < len(strtab) else ''
        raw.append((name, typ & 0xff, val))

    # Section indices in the generated ELF.  Keep them small and fixed: runtime
    # registration uses the same indices for text/data/bss bases.
    S_TEXT, S_DATA, S_BSS = 1, 2, 3
    S_RELTEXT, S_RELDATA, S_SYMTAB, S_STRTAB, S_SHSTRTAB = 4, 5, 6, 7, 8

    # a.out values for defined symbols are contiguous virtual addresses:
    # text at 0, data after text, bss after data.  Convert to section-relative.
    def sec_off(typ, val):
        base = typ & ~N_EXT
        if base == N_TEXT:
            return S_TEXT, val
        if base == N_DATA:
            return S_DATA, val - ts
        if base == N_BSS:
            return S_BSS, val - ts - ds
        return 0, val

    # Build the ELF symbol table.  a.out production symbols carry a leading
    # underscore; PPCR's loader strips it, so do the same here.
    def clean(name):
        return name[1:] if name.startswith('_') else name

    strings = bytearray(b'\0')
    def sindex(name):
        nonlocal strings
        b = name.encode('latin1') + b'\0'
        o = len(strings)
        strings += b
        return o

    ents = [(0, 0, 0, 0, 0, 0)]  # null
    # section symbols used by converted internal relocations
    secsym = {}
    for sec in (S_TEXT, S_DATA, S_BSS):
        secsym[sec] = len(ents)
        ents.append((0, 0, 0, 3, 0, sec))  # local SECTION

    # Map original a.out symbol index -> ELF symbol index for all symbols that
    # relocations may reference, plus every real definition for code analysis.
    amap = {}
    locals_pending = []
    globals_pending = []
    for ai, (name, typ, val) in enumerate(raw):
        base = typ & ~N_EXT
        if base not in (N_UNDF, N_TEXT, N_DATA, N_BSS):
            continue
        if base == N_UNDF and not (typ & N_EXT):
            continue
        sec, off = sec_off(typ, val)
        if base == N_UNDF:
            sec, off = 0, 0
        stype = 2 if base == N_TEXT else (1 if base in (N_DATA, N_BSS) else 0)
        bind = 1 if (typ & N_EXT) or base == N_UNDF else 0
        rec = (sindex(clean(name)), off, 0, (bind << 4) | stype, 0, sec)
        if bind:
            globals_pending.append((ai, rec))
        else:
            locals_pending.append((ai, rec))

    # Local symbols must precede globals in ELF.  sh_info is the first global.
    ordered = locals_pending + globals_pending
    first_global = len(ents) + len(locals_pending)
    for ai, rec in ordered:
        amap[ai] = len(ents)
        ents.append(rec)

    symtab = bytearray()
    for no, val, size, info, other, shndx in ents:
        symtab += struct.pack('>IIIBBH', no, val & 0xffffffff, size, info, other, shndx)

    # Convert relocation records.  Internal a.out records refer to N_TEXT/N_DATA/N_BSS
    # rather than symbols.  WDISP30 addends are byte displacements from the relocated
    # call; absolute relocation addends are contiguous virtual target addresses.
    def one_reloc(buf, count, locsec):
        out = bytearray()
        for i in range(count):
            a, w, addu = struct.unpack('>III', buf[i * 12:i * 12 + 12])
            idx = w >> 8
            ext = (w >> 7) & 1
            typ = w & 31
            add = addu if addu < 0x80000000 else addu - 0x100000000
            etyp = {2: R32, 6: WDISP30, 8: HI22, 11: LO10}.get(typ)
            if etyp is None:
                continue
            if ext:
                si = amap.get(idx)
                if si is None:
                    continue
                # The exact external addend is irrelevant to translation analysis;
                # preserve it for diagnostics.
                eadd = add
            else:
                # Internal target, as a contiguous a.out virtual address.
                if typ == 6:
                    target = a + add
                else:
                    target = add
                if idx == N_TEXT:
                    sec, off = S_TEXT, target
                elif idx == N_DATA:
                    sec, off = S_DATA, target - ts
                elif idx == N_BSS:
                    sec, off = S_BSS, target - ts - ds
                else:
                    continue
                si = secsym[sec]
                eadd = off
            out += struct.pack('>IIi', a, (si << 8) | etyp, eadd)
        return bytes(out)

    reltext = one_reloc(d[troff:troff + trs], trs // 12, S_TEXT)
    reldata = one_reloc(d[droff:droff + drs], drs // 12, S_DATA)

    shstr = b'\0.text\0.data\0.bss\0.rela.text\0.rela.data\0.symtab\0.strtab\0.shstrtab\0'
    def shname(name):
        return shstr.index(name.encode() + b'\0')

    sections = [
        ('', 0, 0, b'', 0, 0, 0, 0),
        ('.text', 1, 6, text, 1, 0, 4, 0),
        ('.data', 1, 3, data, 2, 0, 4, 0),
        ('.bss', 8, 3, b'\0' * bs, 3, 0, 4, 0),  # represented as NOBITS below
        ('.rela.text', 4, 0, reltext, 4, 0, 4, 12),
        ('.rela.data', 4, 0, reldata, 5, 0, 4, 12),
        ('.symtab', 2, 0, bytes(symtab), 6, 0, 4, 16),
        ('.strtab', 3, 0, bytes(strings), 7, 0, 1, 0),
        ('.shstrtab', 3, 0, shstr, 8, 0, 1, 0),
    ]
    links = {S_RELTEXT: (S_SYMTAB, S_TEXT), S_RELDATA: (S_SYMTAB, S_DATA),
             S_SYMTAB: (S_STRTAB, first_global)}

    # Layout: ELF header, section contents in order, then section headers.
    off = 52
    records = []
    body = bytearray()
    for i, (name, typ, flags, content, info, link, align, entsize) in enumerate(sections):
        if typ == 8:  # NOBITS: no bytes in file
            secoff, sz = off, bs
        else:
            a = max(align, 1)
            pad = (-off) % a
            body += b'\0' * pad
            off += pad
            secoff = off
            body += content
            off += len(content)
            sz = len(content)
        if i in links:
            link, info = links[i]
        records.append((shname(name) if name else 0, typ, flags, 0, secoff, sz, link, info, align, entsize))
    shoff = off
    for r in records:
        body += struct.pack('>IIIIIIIIII', *r)
    ehdr = struct.pack('>16sHHIIIIIHHHHHH', b'\x7fELF\x01\x02\x01' + b'\0' * 9,
                       1, 2, 1, 0, 0, shoff, 0, 52, 0, 0, 40, len(records), S_SHSTRTAB)
    return ehdr + bytes(body)


if __name__ == '__main__':
    import sys
    d = open(sys.argv[1], 'rb').read()
    open(sys.argv[2], 'wb').write(convert(d))
