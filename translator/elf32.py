"""Minimal big-endian ELF32 (SPARC) reader: sections, symbols, dynamic info, relocations."""
import struct

SHT_SYMTAB, SHT_STRTAB, SHT_RELA, SHT_NOBITS, SHT_DYNSYM = 2, 3, 4, 8, 11
STT_NOTYPE, STT_OBJECT, STT_FUNC, STT_SECTION, STT_FILE = 0, 1, 2, 3, 4

# SPARC relocation types
R_SPARC = {0: 'NONE', 1: '8', 2: '16', 3: '32', 4: 'DISP8', 5: 'DISP16', 6: 'DISP32',
           7: 'WDISP30', 8: 'WDISP22', 9: 'HI22', 10: '22', 11: '13', 12: 'LO10',
           13: 'GOT10', 14: 'GOT13', 15: 'GOT22', 16: 'PC10', 17: 'PC22', 18: 'WPLT30',
           19: 'COPY', 20: 'GLOB_DAT', 21: 'JMP_SLOT', 22: 'RELATIVE', 23: 'UA32'}


class Section:
    __slots__ = ('idx', 'name', 'type', 'flags', 'addr', 'offset', 'size', 'link', 'info',
                 'align', 'entsize', 'data')


class Symbol:
    __slots__ = ('name', 'value', 'size', 'bind', 'type', 'shndx', 'idx')

    def __repr__(self):
        return f'<Sym {self.name} {self.value:#x} sz={self.size} t={self.type} b={self.bind} sh={self.shndx}>'


class ELF:
    def __init__(self, path_or_bytes):
        d = path_or_bytes if isinstance(path_or_bytes, (bytes, bytearray)) else open(path_or_bytes, 'rb').read()
        self.data = d
        if d[:4] != b'\x7fELF' or d[4] != 1 or d[5] != 2:
            raise ValueError('not ELF32 big-endian')
        (self.e_type, self.e_machine, _, self.e_entry, self.e_phoff, self.e_shoff, self.e_flags,
         _, self.e_phentsize, self.e_phnum, self.e_shentsize, self.e_shnum, self.e_shstrndx) = \
            struct.unpack('>HHIIIIIHHHHHH', d[16:52])
        self.phdrs = []
        for i in range(self.e_phnum):
            o = self.e_phoff + i * self.e_phentsize
            self.phdrs.append(struct.unpack('>IIIIIIII', d[o:o + 32]))
            # (type, offset, vaddr, paddr, filesz, memsz, flags, align)
        self.sections = []
        for i in range(self.e_shnum):
            o = self.e_shoff + i * self.e_shentsize
            s = Section()
            (nm, s.type, s.flags, s.addr, s.offset, s.size, s.link, s.info, s.align, s.entsize) = \
                struct.unpack('>IIIIIIIIII', d[o:o + 40])
            s.idx = i
            s.name = nm
            s.data = b'' if s.type == SHT_NOBITS else d[s.offset:s.offset + s.size]
            self.sections.append(s)
        if self.e_shnum:
            shstr = self.sections[self.e_shstrndx].data
            for s in self.sections:
                s.name = self._str(shstr, s.name)
        self.by_name = {s.name: s for s in self.sections}

    @staticmethod
    def _str(tab, off):
        e = tab.find(b'\0', off)
        return tab[off:e].decode('latin1')

    def symbols(self, kind=SHT_SYMTAB):
        out = []
        for s in self.sections:
            if s.type != kind:
                continue
            strtab = self.sections[s.link].data
            for i in range(s.size // 16):
                nm, val, sz, info, other, shndx = struct.unpack('>IIIBBH', s.data[i * 16:i * 16 + 16])
                y = Symbol()
                y.name = self._str(strtab, nm)
                y.value, y.size, y.bind, y.type, y.shndx, y.idx = val, sz, info >> 4, info & 15, shndx, i
                out.append(y)
        return out

    def relocs(self, sec):
        """Yield (offset, type, symidx, addend) for a RELA section."""
        d = sec.data
        for i in range(sec.size // 12):
            off, info, add = struct.unpack('>IIi', d[i * 12:i * 12 + 12])
            yield off, info & 0xff, info >> 8, add

    def dynamic(self):
        s = self.by_name.get('.dynamic')
        out = []
        if not s:
            return out
        for i in range(s.size // 8):
            t, v = struct.unpack('>iI', s.data[i * 8:i * 8 + 8])
            if t == 0:
                break
            out.append((t, v))
        return out

    def needed(self):
        dynstr = self.by_name['.dynstr'].data
        return [self._str(dynstr, v) for t, v in self.dynamic() if t == 1]

    def plt_imports(self):
        """Map PLT entry address -> imported symbol name (SPARC: reloc offset == plt entry)."""
        res = {}
        rp = self.by_name.get('.rela.plt')
        if not rp:
            return res
        dsyms = self.symbols(SHT_DYNSYM)
        for off, typ, si, add in self.relocs(rp):
            res[off] = dsyms[si].name
        return res

    def read(self, addr, n):
        """Read n bytes at virtual address from loaded (PROGBITS) sections."""
        for s in self.sections:
            if s.addr and s.type != SHT_NOBITS and s.addr <= addr and addr + n <= s.addr + s.size:
                return s.data[addr - s.addr:addr - s.addr + n]
        return None
