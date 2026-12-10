#!/usr/bin/env python3
"""
sparc2c - static translator from SPARC V8 (Solaris) ELF code to portable C.

Each code region (delimited by symbols) becomes a C function

    uint32_t F_<addr>(CPU *C, uint32_t ep)

which starts executing at guest address `ep` (any registered entry of the region) and
returns the guest address control leaves to.  A `call` becomes a native C call
followed by a check that the callee returned to the call's continuation (pc+8, or
pc+12 for struct-returning calls); otherwise the returned PC is propagated upward
to the dispatcher.  This keeps setjmp/longjmp, PCR thread switches and setcontext
exact without any runtime code generation.

Usage: sparc2c.py <elf> <outdir> [--module NAME] [--max-per-file N]
"""
import sys, os, bisect, struct, json, argparse, collections

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from elf32 import ELF, SHT_NOBITS, STT_FUNC, STT_NOTYPE, STT_OBJECT, SHT_SYMTAB, SHT_DYNSYM
from sparc import Insn, BICC

SHF_ALLOC, SHF_EXEC = 2, 4


def hx(v):
    return f'0x{v & 0xffffffff:x}u'


def write_if_changed(path, text):
    try:
        if open(path).read() == text:
            return
    except FileNotFoundError:
        pass
    with open(path, 'w') as f:
        f.write(text)


class Image:
    """Code/data view of an executable ELF for analysis."""

    def __init__(self, path):
        self.elf = e = ELF(path)
        self.path = path
        self.text = []   # (start, end, bytes)
        self.plt = None
        for s in e.sections:
            if s.addr and (s.flags & SHF_ALLOC) and (s.flags & SHF_EXEC) and s.type != SHT_NOBITS:
                if s.name == '.plt':
                    self.plt = (s.addr, s.addr + s.size)
                    continue
                self.text.append((s.addr, s.addr + s.size, s.data))
        self.text.sort()
        self.imports = e.plt_imports() if e.by_name.get('.rela.plt') else {}
        syms = e.symbols(SHT_SYMTAB) or e.symbols(SHT_DYNSYM)
        self.syms = syms
        self.names = collections.defaultdict(list)
        for y in syms:
            if y.name and y.type in (STT_FUNC, STT_NOTYPE, STT_OBJECT) and y.shndx not in (0, 0xfff1, 0xfff2):
                self.names[y.value].append(y.name)

    def in_text(self, a):
        for s, e, _ in self.text:
            if s <= a < e:
                return True
        return False

    def word(self, a):
        for s, e, d in self.text:
            if s <= a and a + 4 <= e:
                o = a - s
                return struct.unpack('>I', d[o:o + 4])[0]
        return None

    def section_end(self, a):
        for s, e, _ in self.text:
            if s <= a < e:
                return e
        return a

    def read(self, a, n):
        return self.elf.read(a, n)

    relocs = {}
    module = False

    def reloc_target(self, a):
        return None


R_SPARC_32, R_SPARC_WDISP30, R_SPARC_WDISP22, R_SPARC_HI22, R_SPARC_13, R_SPARC_LO10 = 3, 7, 8, 9, 11, 12
SIMM13_RELOCS = (R_SPARC_13, R_SPARC_LO10)


class SynSym:
    __slots__ = ('name', 'value', 'size', 'type', 'shndx', 'bind')


class ObjImage:
    """Code/data view of a relocatable ELF (.o) loaded by PCR's incremental loader.

    Every allocated section i gets the synthetic address range (i << 24) .. (i << 24) + size;
    the generated code maps a synthetic address to the real one through the per-section
    base table MODSEC[] that the runtime fills in when the loader has placed the module.
    Relocated instruction fields are read back from the patched instruction at run time."""

    def __init__(self, path, data=None):
        self.elf = e = ELF(data if data is not None else path)
        self.path = path
        self.text = []
        self.plt = None
        self.imports = {}
        self.module = True
        self.secs = {}
        for i, sec in enumerate(e.sections):
            if (sec.flags & SHF_ALLOC) and i < 255:
                self.secs[i] = sec
                if (sec.flags & SHF_EXEC) and sec.type != SHT_NOBITS and sec.size:
                    self.text.append((i << 24, (i << 24) + sec.size, sec.data))
        self.text.sort()
        raw = e.symbols(SHT_SYMTAB)
        self.rawsyms = raw
        self.syms = []
        self.names = collections.defaultdict(list)
        for y in raw:
            if y.shndx in self.secs and y.type in (STT_FUNC, STT_NOTYPE, STT_OBJECT):
                z = SynSym()
                z.name, z.size, z.type, z.shndx, z.bind = y.name, y.size, y.type, y.shndx, y.bind
                z.value = (y.shndx << 24) + y.value
                self.syms.append(z)
                if y.name:
                    self.names[z.value].append(y.name)
        # relocations: synthetic address -> (type, synthetic target or None, symbol name, addend)
        self.relocs = {}
        for rs in e.sections:
            if rs.type != 4:     # SHT_RELA
                continue
            tgt = rs.info
            if tgt not in self.secs:
                continue
            for off, typ, si, add in e.relocs(rs):
                y = raw[si] if si < len(raw) else None
                t = None
                nm = y.name if y else ''
                if y is not None and y.shndx in self.secs:
                    t = ((y.shndx << 24) + y.value + add) & 0xffffffff
                self.relocs[(tgt << 24) + off] = (typ, t, nm, add)

    def in_text(self, a):
        for s, e, _ in self.text:
            if s <= a < e:
                return True
        return False

    def word(self, a):
        for s, e, d in self.text:
            if s <= a and a + 4 <= e:
                o = a - s
                return struct.unpack('>I', d[o:o + 4])[0]
        return None

    def read(self, a, n):
        sec = self.secs.get(a >> 24)
        o = a & 0xffffff
        if sec is None or sec.type == SHT_NOBITS or o + n > sec.size:
            return None
        return sec.data[o:o + n]

    def section_end(self, a):
        for s, e, _ in self.text:
            if s <= a < e:
                return e
        return a

    def reloc_target(self, a):
        r = self.relocs.get(a)
        return r[1] if r else None


class Translator:
    def __init__(self, img, log=print):
        self.img = img
        self.log = log
        starts = set()
        self.entries = collections.defaultdict(set)
        self.func_syms = set()
        for y in img.syms:
            if y.shndx in (0, 0xfff1, 0xfff2) or y.value & 3 or not img.in_text(y.value):
                continue
            if y.type in (STT_FUNC, STT_NOTYPE, STT_OBJECT):
                starts.add(y.value)
            if y.type == STT_FUNC:
                self.func_syms.add(y.value)
        for s, e, _ in img.text:
            starts.add(s)
        if img.in_text(img.elf.e_entry):
            starts.add(img.elf.e_entry)
            self.func_syms.add(img.elf.e_entry)
        self.starts = sorted(starts)
        self.icache = {}
        self.safepoints = set()
        self.data_ptrs = set()
        self.warnings = collections.Counter()
        self.call_targets = set()
        self.module = None
        self.hooks = {}
        self.overrides = {}   # region start -> native thunk name

    # ------------------------------------------------------------------ helpers
    def region_of(self, a):
        i = bisect.bisect_right(self.starts, a) - 1
        return self.starts[i] if i >= 0 else None

    def region_end(self, r):
        i = bisect.bisect_right(self.starts, r)
        end = self.img.section_end(r)
        if i < len(self.starts) and self.starts[i] < end:
            return self.starts[i]
        return end

    def insn(self, a):
        x = self.icache.get(a)
        if x is None:
            w = self.img.word(a)
            if w is None:
                return None
            x = Insn(a, w)
            self.icache[a] = x
        return x

    def is_import(self, a):
        return self.img.plt and self.img.plt[0] <= a < self.img.plt[1]

    def add_entry(self, a, why):
        if a & 3 or not self.img.in_text(a):
            return False
        r = self.region_of(a)
        if r is None:
            return False
        if a not in self.entries[r]:
            self.entries[r].add(a)
            self.dirty.add(r)
            return True
        return False

    # ------------------------------------------------------------------ analysis
    def scan_data_pointers(self):
        """Code addresses stored in data (function pointer tables, jump tables, descriptors)."""
        e = self.img.elf
        n = 0
        if self.img.module:
            for a, (typ, t, nm, add) in self.img.relocs.items():
                if t is not None and not (t & 3) and self.img.in_text(t):
                    self.data_ptrs.add(t)
                    n += 1
            self.log(f'  relocations pointing into text: {n} ({len(self.data_ptrs)} distinct)')
            return
        for s in e.sections:
            # .text is included: Sun cc / Mesa-generated switch tables live inline after the jmp
            # (their words decode as unimp/bn because code addresses have a zero top byte)
            if not s.addr or not (s.flags & SHF_ALLOC) or s.type == SHT_NOBITS:
                continue
            if s.name == '.plt':
                continue
            d = s.data
            cnt = len(d) // 4
            base = s.addr
            off = (-base) & 3
            ws = struct.unpack(f'>{(len(d) - off) // 4}I', d[off:off + ((len(d) - off) // 4) * 4])
            for v in ws:
                if not (v & 3) and self.img.in_text(v):
                    self.data_ptrs.add(v)
                    n += 1
        self.log(f'  data words pointing into text: {n} ({len(self.data_ptrs)} distinct)')

    def analyze(self):
        self.dirty = set()
        for a in self.func_syms:
            self.add_entry(a, 'sym')
        self.scan_data_pointers()
        for a in self.data_ptrs:
            # only accept if it starts with a decodable instruction
            x = self.insn(a)
            if x is not None and x.valid and x.kind not in ('unimp',):
                self.add_entry(a, 'data')
        self.reach = {}      # region -> dict addr -> role ('s' standalone / 'd' delay-only)
        self.labels = collections.defaultdict(set)
        rounds = 0
        while self.dirty:
            rounds += 1
            todo = sorted(self.dirty)
            self.dirty = set()
            for r in todo:
                self.analyze_region(r)
        self.log(f'  analysis converged after {rounds} rounds; '
                 f'{sum(1 for r in self.entries if self.entries[r])} regions with entries, '
                 f'{sum(len(v) for v in self.entries.values())} entries')

    def analyze_region(self, r):
        end = self.region_end(r)
        reach = self.reach.setdefault(r, {})
        labels = self.labels[r]
        work = [a for a in self.entries[r] if reach.get(a) != 's']
        for a in work:
            labels.add(a)
        while work:
            a = work.pop()
            while True:
                if a < r or a >= end:
                    # flowed out of region: entry of the following region
                    self.add_entry(a, 'fall')
                    break
                if reach.get(a) == 's':
                    break
                reach[a] = 's'
                x = self.insn(a)
                if x is None or not x.valid or x.kind == 'unimp':
                    break
                if x.kind == 'sethi' and x.rd:
                    self.track_const(a, x, end)
                if not x.cti:
                    if x.kind == 'ticc':
                        # resume point after traps (signal delivery / setcontext)
                        self.mark_cont(r, end, a + 4, labels, [])
                    a += 4
                    continue
                # CTI with delay slot
                d = self.insn(a + 4)
                if d is not None and reach.get(a + 4) is None:
                    reach[a + 4] = 'd'
                    if d.valid and d.kind == 'sethi' and d.rd:
                        self.track_const(a + 4, d, end)   # a function address built in a delay slot
                if d is not None and d.cti:
                    self.warnings['dcti-couple'] += 1
                if x.kind == 'call':
                    t = x.target
                    if a in self.img.relocs:
                        t = self.img.reloc_target(a)
                    if t is not None and not self.is_import(t):
                        self.add_entry(t, 'call')
                        self.call_targets.add(t)
                    cont = a + 8
                    nx = self.insn(cont)
                    self.mark_cont(r, end, cont, labels, work)
                    if nx is not None and nx.kind == 'unimp':
                        self.mark_cont(r, end, a + 12, labels, work)
                    break
                if x.kind == 'jmpl':
                    if x.rd == 0 and not x.i and not x.is_ret():
                        for t in self.pcrel_table_targets(a, x):
                            if r <= t < end:
                                labels.add(t)
                                self.entries[r].add(t)
                                if reach.get(t) != 's':
                                    work.append(t)
                            else:
                                self.add_entry(t, 'pcrel-table')
                        for t in self.block_table_targets(a, x, r, end):
                            if r <= t < end:
                                labels.add(t)
                                self.entries[r].add(t)
                                if reach.get(t) != 's':
                                    work.append(t)
                            else:
                                self.add_entry(t, 'blocktable')
                        for t in self.reltable_targets(a, x):
                            if r <= t < end:
                                labels.add(t)
                                self.entries[r].add(t)
                                if reach.get(t) != 's':
                                    work.append(t)
                            else:
                                self.add_entry(t, 'reltable')
                    if x.rd != 0:
                        self.mark_cont(r, end, a + 8, labels, work)
                        nx = self.insn(a + 8)
                        if nx is not None and nx.kind == 'unimp':
                            self.mark_cont(r, end, a + 12, labels, work)
                    break
                # bicc / fbfcc
                t = x.target
                if a in self.img.relocs:
                    self.warnings['reloc-branch'] += 1
                    t = self.img.reloc_target(a)
                    if t is not None:
                        self.add_entry(t, 'branch')
                    if x.cond == 8:
                        break
                    labels.add(a + 8)
                    a += 8
                    continue
                always = x.cond == 8
                never = x.cond == 0
                if not never:
                    if r <= t < end:
                        labels.add(t)
                        if t <= a:
                            self.safepoints.add(t)
                            self.entries[r].add(t)
                        if reach.get(t) != 's':
                            work.append(t)
                    else:
                        self.add_entry(t, 'branch')
                if always:
                    break
                labels.add(a + 8)
                a += 8
                continue

    def const_of(self, a, reg, limit=24):
        """Value of `reg` computed by sethi + or/add shortly before address a, or None."""
        lo = None
        for k in range(1, limit):
            y = self.insn(a - 4 * k)
            if y is None or not y.valid:
                return None
            if y.kind == 'alu' and y.name in ('or', 'add') and y.rd == reg and y.i:
                if y.rs1 == reg or lo is None:
                    lo = (y.name, y.imm, y.rs1)
                    if y.rs1 != reg:
                        reg = y.rs1
                    continue
            if y.kind == 'sethi' and y.rd == reg and y.pc in self.img.relocs:
                return self.img.reloc_target(y.pc)
            if y.kind == 'sethi' and y.rd == reg:
                v = y.imm
                if lo:
                    v = (v + lo[1]) & 0xffffffff if lo[0] == 'add' else v | (lo[1] & 0x3ff)
                return v
            if y.rd == reg and y.kind in ('alu', 'mem', 'sethi') and y.kind != 'nop':
                return None
        return None

    def pcrel_table_targets(self, a, x):
        """SPARC PIC jump tables whose entries are offsets from a `call .+8` anchor:
             cmp rI,n ; bgu default ; sll rI,2,rI ; call L ; sethi %hi(0),rT
           L: or rT,disp,rT ; add rI,rT,rI ; ld [o7+rI],rI ; jmp o7+rI
           table: .word case0-L, case1-L, ...
        The same anchor form is used for perfect-hash tables of (key, jump offset)
        pairs, where the jump load is `[slot + 4]`."""
        if 15 not in (x.rs1, x.rs2):
            return []
        jr = x.rs2 if x.rs1 == 15 else x.rs1
        ld = None
        for k in range(1, 10):
            y = self.insn(a - 4 * k)
            if y is None:
                break
            if y.kind == 'mem' and y.name == 'ld' and y.rd == jr:
                ld = y
                break
        if ld is None:
            return []
        anchor = None
        for k in range(1, 45):
            y = self.insn(a - 4 * k)
            if y is None:
                break
            if y.kind == 'call':
                if y.target == (y.pc + 8) & 0xffffffff:
                    anchor = y.pc
                break
        if anchor is None:
            return []

        # The displacement after the anchor names the table.  In practice these
        # tables are immediately after the jump's delay slot; use the computed
        # displacement when it agrees with the text, with the inline position as fallback.
        table = a + 8
        d = self.insn(anchor + 4)
        if d is not None and d.kind == 'sethi':
            for k in range(2, 7):
                y = self.insn(anchor + 4 * k)
                if y is None:
                    break
                if y.kind == 'alu' and y.name in ('or', 'add') and y.i and y.rd == d.rd and y.rs1 == d.rd:
                    disp = (d.imm + y.imm) & 0xffffffff if y.name == 'add' else d.imm | (y.imm & 0x3ff)
                    cand = (anchor + disp) & 0xffffffff
                    if self.img.in_text(cand):
                        table = cand
                    break

        positions = []
        if ld.i and ld.imm == 4:
            # Perfect-hash table: fixed-size slots of (key, offset).  Collision-table
            # versions mask byte offsets by 0x78/0xf8/...; single-probe versions mask
            # slot numbers by 0xf/0x1f/... before shifting them by three.
            mask = None
            for k in range(1, 45):
                y = self.insn(ld.pc - 4 * k)
                if y is None:
                    break
                if y.kind == 'alu' and y.name == 'and' and y.i and 0 < y.imm < 4096:
                    mask = y.imm
                    break
            slots = 16
            if mask is not None:
                power2 = lambda v: v > 0 and not (v & (v - 1))
                if power2(mask + 1):
                    slots = mask + 1
                elif power2(mask + 8):
                    slots = (mask + 8) // 8
            positions = [table + 4 + 8 * n for n in range(slots)]
        elif not ld.i and 15 in (ld.rs1, ld.rs2):
            # Dense switch table: the range check immediately before the PIC anchor
            # gives the number of entries (`cmp index,n` accepts 0..n).
            count = None
            for b in range(anchor - 4, anchor - 140, -4):
                y = self.insn(b)
                if y is None:
                    continue
                if y.kind == 'alu' and y.name == 'subcc' and y.rd == 0 and y.i and 0 < y.imm < 4096:
                    z = self.insn(b + 4)
                    if z is not None and z.kind == 'bicc' and z.cond in (4, 12):   # bleu / bgu
                        count = y.imm + 1
                        break
            if count is None:
                return []
            positions = [table + 4 * n for n in range(count)]
        else:
            return []

        out = []
        seen = set()
        for p in positions:
            w = self.img.word(p)
            if w is None:
                continue
            off = w if w < 0x80000000 else w - 0x100000000
            t = (anchor + off) & 0xffffffff
            if t in seen or t & 3 or not self.img.in_text(t):
                continue
            xx = self.insn(t)
            if xx is not None and xx.valid and xx.kind != 'unimp':
                seen.add(t)
                out.append(t)
        if out:
            self.warnings['pcrel-table'] += 1
        return out

    def block_table_targets(self, a, x, r, end):
        """Computed jump into equally sized code blocks (Sun cc, libm):
             sethi/or B,rB ; and rN,mask,rI ; sll rI,s,rI ; jmp rB + rI"""
        out = []
        for base, idx in ((x.rs1, x.rs2), (x.rs2, x.rs1)):
            B = self.const_of(a, base)
            if B is None or not self.img.in_text(B):
                continue
            shift = mask = None
            reg = idx
            for k in range(1, 12):
                y = self.insn(a - 4 * k)
                if y is None:
                    break
                if y.kind == 'alu' and y.rd == reg and y.i:
                    if y.name == 'sll' and shift is None:
                        shift = y.imm & 31
                        reg = y.rs1
                        continue
                    if y.name == 'and' and shift is not None:
                        mask = y.imm
                        break
                if y.rd == reg and y.kind in ('alu', 'mem', 'sethi'):
                    break
            if shift is None or shift < 2:
                continue
            n = mask + 1 if mask is not None and 0 <= mask < 256 else 16
            for i in range(n):
                t = B + (i << shift)
                if not self.img.in_text(t):
                    break
                xx = self.insn(t)
                if xx is None or not xx.valid:
                    break
                out.append(t)
            if out:
                self.warnings['blocktable'] += 1
                return out
        return out

    def reltable_targets(self, a, x):
        """Switch dispatch through a table of offsets relative to its base:
             sethi %hi(T),rB ; add rB,%lo(T),rB ; cmp rI,N ; bgu dflt ; sll rI,2,rI
             ld [rI + rB], rO ; jmp rO + rB"""
        out = []
        for base, off in ((x.rs1, x.rs2), (x.rs2, x.rs1)):
            ld_at = None
            for k in range(1, 12):
                y = self.insn(a - 4 * k)
                if y is None:
                    break
                if y.kind == 'mem' and y.name == 'ld' and y.rd == off and not y.i and base in (y.rs1, y.rs2):
                    ld_at = a - 4 * k
                    break
                if y.rd == off and y.kind in ('alu', 'mem', 'sethi'):
                    break
            if ld_at is None:
                continue
            T = self.const_of(ld_at, base)
            if T is None:
                continue
            n = None
            for k in range(1, 16):
                y = self.insn(ld_at - 4 * k)
                if y is None:
                    break
                if y.kind == 'alu' and y.name == 'subcc' and y.rd == 0 and y.i:
                    nb = self.insn(ld_at - 4 * k + 4)
                    if nb is not None and nb.kind == 'bicc' and nb.cond in (4, 12):   # bleu / bgu
                        n = y.imm + 1
                    break
            cnt = n if n and 0 < n <= 4096 else 512
            for i in range(cnt):
                b = self.img.read(T + 4 * i, 4)
                if b is None:
                    break
                t = (T + struct.unpack('>i', b)[0]) & 0xffffffff
                if t & 3 or not self.img.in_text(t):
                    if n is None:
                        break
                    continue
                out.append(t)
            if out:
                self.warnings['reltable'] += 1
                return out
        return out

    def mark_cont(self, r, end, c, labels, work):
        if r <= c < end:
            labels.add(c)
            self.entries[r].add(c)
            work.append(c)
        else:
            self.add_entry(c, 'cont')

    def track_const(self, a, x, end):
        """sethi %hi(X),rd ; ... or/add rd,%lo(X),rd2  => X may be a code address.
        The sethi may sit in a branch's delay slot (often annulled: "be,a L ; sethi %hi(F),%o2"
        with "or %o2,%lo(F),%o2" at L): the target path is scanned too."""
        if a in self.img.relocs:
            return
        p = self.insn(a - 4)
        if p is not None and p.kind in ('bicc', 'fbfcc') and p.target is not None:
            self.track_const_from(p.target - 4, x)
        self.track_const_from(a, x)

    def track_const_from(self, a, x):
        hi = x.imm
        for k in range(1, 6):
            y = self.insn(a + 4 * k)
            if y is None:
                return
            if y.kind == 'alu' and y.name in ('or', 'add') and y.i and y.rs1 == x.rd:
                v = (hi + (y.imm & 0xffffffff)) & 0xffffffff if y.name == 'add' else hi | (y.imm & 0x3ff)
                if not (v & 3) and self.img.in_text(v):
                    xx = self.insn(v)
                    if xx is not None and xx.valid:
                        self.add_entry(v, 'const')
                return
            if y.kind == 'jmpl' and y.rs1 == x.rd and y.i:
                v = (hi + y.imm) & 0xffffffff
                if not (v & 3) and self.img.in_text(v) and not self.is_import(v):
                    self.add_entry(v, 'jmpconst')
                return
            if y.rd == x.rd and y.kind in ('alu', 'mem', 'sethi'):
                return

    # ------------------------------------------------------------------ codegen
    def R(self, n):
        if n == 0:
            return '0u'
        if n < 8:
            return f'C->g[{n}]'
        return f'w[{n - 8}]'

    def set_r(self, n, e):
        if n == 0:
            return f'(void)({e});'
        return f'{self.R(n)} = {e};'

    def rimm(self, x):
        """simm13 field, read from the patched instruction when the loader relocates it."""
        r = self.img.relocs.get(x.pc)
        if r is not None and r[0] in SIMM13_RELOCS:
            return f'RIMM13({self.P(x.pc)})'
        return None

    def op2(self, x):
        if x.i:
            return self.rimm(x) or hx(x.imm)
        return self.R(x.rs2)

    def ea(self, x):
        if x.i and self.rimm(x):
            ri = self.rimm(x)
            return ri if x.rs1 == 0 else f'({self.R(x.rs1)} + {ri})'
        if x.i:
            if x.rs1 == 0:
                return hx(x.imm)
            return f'({self.R(x.rs1)} + {hx(x.imm)})' if x.imm else self.R(x.rs1)
        if x.rs2 == 0:
            return self.R(x.rs1)
        return f'({self.R(x.rs1)} + {self.R(x.rs2)})'

    def P(self, a):
        return f'P({hx(a)})'

    def gen_simple(self, x, o, cc):
        """Emit a non-CTI instruction. cc: dict tracking statically known cc setter in this block."""
        n = x.name
        a = self.R(x.rs1)
        b = self.op2(x)
        rd = x.rd
        if x.kind == 'nop':
            return
        if x.kind == 'sethi':
            if n != 'nop':
                if x.pc in self.img.relocs:
                    o.append(self.set_r(rd, f'(LD32({self.P(x.pc)}) << 10)'))
                else:
                    o.append(self.set_r(rd, hx(x.imm)))
            return
        if x.kind == 'alu':
            simple = {'add': f'{a} + {b}', 'and': f'{a} & {b}', 'or': f'{a} | {b}', 'xor': f'{a} ^ {b}',
                      'sub': f'{a} - {b}', 'andn': f'{a} & ~{b}', 'orn': f'{a} | ~{b}',
                      'xnor': f'~({a} ^ {b})', 'sll': f'{a} << ({b} & 31)', 'srl': f'{a} >> ({b} & 31)',
                      'sra': f'(uint32_t)((int32_t){a} >> ({b} & 31))'}
            if n in simple:
                o.append(self.set_r(rd, simple[n]))
                return
            if n in ('addcc', 'subcc'):
                op = 'ADD' if n == 'addcc' else 'SUB'
                o.append(f'{{ uint32_t a_ = {a}, b_ = {b}; cc_a = a_; cc_b = b_; cc_r = a_ {"+" if op == "ADD" else "-"} b_; '
                         f'C->cc_op = CC_{op}; C->cc_a = a_; C->cc_b = b_; C->cc_r = cc_r; {self.set_r(rd, "cc_r")} }}')
                cc['op'] = op
                return
            if n in ('andcc', 'orcc', 'xorcc', 'andncc', 'orncc', 'xnorcc'):
                e = {'andcc': f'{a} & {b}', 'orcc': f'{a} | {b}', 'xorcc': f'{a} ^ {b}',
                     'andncc': f'{a} & ~{b}', 'orncc': f'{a} | ~{b}', 'xnorcc': f'~({a} ^ {b})'}[n]
                o.append(f'{{ cc_r = {e}; C->cc_op = CC_LOGIC; C->cc_r = cc_r; {self.set_r(rd, "cc_r")} }}')
                cc['op'] = 'LOGIC'
                return
            if n in ('addx', 'subx', 'addxcc', 'subxcc', 'umul', 'smul', 'umulcc', 'smulcc', 'udiv', 'sdiv',
                     'udivcc', 'sdivcc', 'mulscc', 'taddcc', 'tsubcc', 'taddcctv', 'tsubcctv'):
                o.append(f'{{ uint32_t v_ = rt_{n}(C, {a}, {b}, {hx(x.pc)}); {self.set_r(rd, "v_")} }}')
                if n.endswith('cc') or n.endswith('tv'):
                    cc['op'] = None
                return
            if n == 'rdasr':
                if x.rs1 == 0:
                    o.append(self.set_r(rd, 'C->y'))
                else:
                    o.append('__atomic_thread_fence(__ATOMIC_SEQ_CST); /* stbar */')
                return
            if n == 'wrasr':
                o.append(f'C->y = {a} ^ {b};')
                return
            if n == 'save':
                o.append(f'{{ uint32_t v_ = {a} + {b}; w = rt_save(C, w); {self.set_r(rd, "v_")} }}')
                return
            if n == 'restore':
                o.append(f'{{ uint32_t v_ = {a} + {b}; w = rt_restore(C, w); {self.set_r(rd, "v_")} }}')
                return
            if n == 'flush':
                o.append('/* flush */')
                return
        if x.kind == 'mem':
            ea = self.ea(x)
            if n == 'ld':
                o.append(self.set_r(rd, f'LD32({ea})'))
            elif n == 'ldub':
                o.append(self.set_r(rd, f'LDU8({ea})'))
            elif n == 'ldsb':
                o.append(self.set_r(rd, f'LDS8({ea})'))
            elif n == 'lduh':
                o.append(self.set_r(rd, f'LDU16({ea})'))
            elif n == 'ldsh':
                o.append(self.set_r(rd, f'LDS16({ea})'))
            elif n == 'st':
                o.append(f'ST32({ea}, {self.R(rd)});')
            elif n == 'stb':
                o.append(f'ST8({ea}, {self.R(rd)});')
            elif n == 'sth':
                o.append(f'ST16({ea}, {self.R(rd)});')
            elif n == 'ldd':
                e = rd & ~1
                o.append(f'{{ uint32_t a_ = {ea}; uint32_t h_ = LD32(a_), l_ = LD32(a_ + 4); '
                         f'{self.set_r(e, "h_")} {self.set_r(e + 1, "l_")} }}')
            elif n == 'std':
                e = rd & ~1
                o.append(f'{{ uint32_t a_ = {ea}; ST32(a_, {self.R(e)}); ST32(a_ + 4, {self.R(e + 1)}); }}')
            elif n == 'ldstub':
                o.append(self.set_r(rd, f'LDSTUB({ea})'))
            elif n == 'swap':
                o.append(f'{{ uint32_t a_ = {ea}; {self.set_r(rd, f"SWAP32(a_, {self.R(rd)})")} }}')
            elif n == 'ldf':
                o.append(f'C->f[{rd}] = LD32({ea});')
            elif n == 'lddf':
                e = rd & ~1
                o.append(f'{{ uint32_t a_ = {ea}; C->f[{e}] = LD32(a_); C->f[{e + 1}] = LD32(a_ + 4); }}')
            elif n == 'stf':
                o.append(f'ST32({ea}, C->f[{rd}]);')
            elif n == 'stdf':
                e = rd & ~1
                o.append(f'{{ uint32_t a_ = {ea}; ST32(a_, C->f[{e}]); ST32(a_ + 4, C->f[{e + 1}]); }}')
            elif n == 'ldfsr':
                o.append(f'rt_set_fsr(C, LD32({ea}));')
            elif n == 'stfsr':
                o.append(f'ST32({ea}, C->fsr);')
            else:
                raise ValueError(n)
            return
        if x.kind == 'fpop':
            o.append(self.gen_fp(x))
            if x.name.startswith('fcmp'):
                cc['fop'] = True
            return
        raise ValueError(f'cannot emit {x}')

    def gen_fp(self, x):
        n, rd, a, b = x.name, x.rd, x.rs1, x.rs2
        S = lambda r: f'FGS(C,{r})'
        D = lambda r: f'FGD(C,{r & ~1})'
        Q = lambda r: f'FGQ(C,{r & ~3})'
        if n == 'fmovs':
            return f'C->f[{rd}] = C->f[{b}];'
        if n == 'fnegs':
            return f'C->f[{rd}] = C->f[{b}] ^ 0x80000000u;'
        if n == 'fabss':
            return f'C->f[{rd}] = C->f[{b}] & 0x7fffffffu;'
        if n == 'fmovd':
            return f'C->f[{rd & ~1}] = C->f[{b & ~1}]; C->f[{(rd & ~1) + 1}] = C->f[{(b & ~1) + 1}];'
        if n == 'fnegd':
            return f'C->f[{rd & ~1}] = C->f[{b & ~1}] ^ 0x80000000u; C->f[{(rd & ~1) + 1}] = C->f[{(b & ~1) + 1}];'
        if n == 'fabsd':
            return f'C->f[{rd & ~1}] = C->f[{b & ~1}] & 0x7fffffffu; C->f[{(rd & ~1) + 1}] = C->f[{(b & ~1) + 1}];'
        ops = {'add': '+', 'sub': '-', 'mul': '*', 'div': '/'}
        qops = {'add': 'QADD', 'sub': 'QSUB', 'mul': 'QMUL', 'div': 'QDIV'}
        for k, sym in ops.items():
            if n == f'f{k}s':
                return f'FSS(C,{rd}, {S(a)} {sym} {S(b)});'
            if n == f'f{k}d':
                return f'FSD(C,{rd & ~1}, {D(a)} {sym} {D(b)});'
            if n == f'f{k}q':
                return f'FSQ(C,{rd & ~3}, {qops[k]}({Q(a)}, {Q(b)}));'
        m = {'fsqrts': f'FSS(C,{rd}, sqrtf({S(b)}));', 'fsqrtd': f'FSD(C,{rd & ~1}, sqrt({D(b)}));',
             'fsqrtq': f'FSQ(C,{rd & ~3}, sqrtq_({Q(b)}));',
             'fsmuld': f'FSD(C,{rd & ~1}, (double){S(a)} * (double){S(b)});',
             'fdmulq': f'FSQ(C,{rd & ~3}, QMUL(QFROMD({D(a)}), QFROMD({D(b)})));',
             'fitos': f'FSS(C,{rd}, (float)(int32_t)C->f[{b}]);',
             'fitod': f'FSD(C,{rd & ~1}, (double)(int32_t)C->f[{b}]);',
             'fitoq': f'FSQ(C,{rd & ~3}, QFROMI((int32_t)C->f[{b}]));',
             'fdtos': f'FSS(C,{rd}, (float){D(b)});', 'fstod': f'FSD(C,{rd & ~1}, (double){S(b)});',
             'fqtos': f'FSS(C,{rd}, QTOS({Q(b)}));', 'fqtod': f'FSD(C,{rd & ~1}, QTOD({Q(b)}));',
             'fstoq': f'FSQ(C,{rd & ~3}, QFROMS({S(b)}));', 'fdtoq': f'FSQ(C,{rd & ~3}, QFROMD({D(b)}));',
             'fstoi': f'C->f[{rd}] = f2i_((double){S(b)});', 'fdtoi': f'C->f[{rd}] = f2i_({D(b)});',
             'fqtoi': f'C->f[{rd}] = QTOI({Q(b)});',
             'fcmps': f'rt_fcmp(C, (double){S(a)}, (double){S(b)}, 0);',
             'fcmpd': f'rt_fcmp(C, {D(a)}, {D(b)}, 0);',
             'fcmpq': f'rt_qcmp(C, {Q(a)}, {Q(b)}, 0);',
             'fcmpes': f'rt_fcmp(C, (double){S(a)}, (double){S(b)}, 1);',
             'fcmped': f'rt_fcmp(C, {D(a)}, {D(b)}, 1);',
             'fcmpeq': f'rt_qcmp(C, {Q(a)}, {Q(b)}, 1);'}
        return m[n]

    def cond_expr(self, x, cc):
        if x.kind == 'fbfcc':
            return f'FCOND_{x.cond}(C)'
        c = BICC[x.cond]
        op = cc.get('op')
        if op == 'SUB':
            fast = {'e': 'cc_r == 0', 'ne': 'cc_r != 0', 'l': '(int32_t)cc_a < (int32_t)cc_b',
                    'le': '(int32_t)cc_a <= (int32_t)cc_b', 'g': '(int32_t)cc_a > (int32_t)cc_b',
                    'ge': '(int32_t)cc_a >= (int32_t)cc_b', 'cs': 'cc_a < cc_b', 'cc': 'cc_a >= cc_b',
                    'leu': 'cc_a <= cc_b', 'gu': 'cc_a > cc_b', 'neg': '(int32_t)cc_r < 0',
                    'pos': '(int32_t)cc_r >= 0'}
            if c in fast:
                return fast[c]
        if op == 'LOGIC':
            fast = {'e': 'cc_r == 0', 'ne': 'cc_r != 0', 'l': '(int32_t)cc_r < 0', 'ge': '(int32_t)cc_r >= 0',
                    'le': '(int32_t)cc_r <= 0', 'g': '(int32_t)cc_r > 0', 'neg': '(int32_t)cc_r < 0',
                    'pos': '(int32_t)cc_r >= 0', 'cs': '0', 'cc': '1', 'vs': '0', 'vc': '1',
                    'leu': 'cc_r == 0', 'gu': 'cc_r != 0'}
            if c in fast:
                return fast[c]
        if op == 'ADD':
            fast = {'e': 'cc_r == 0', 'ne': 'cc_r != 0', 'neg': '(int32_t)cc_r < 0', 'pos': '(int32_t)cc_r >= 0',
                    'cs': 'cc_r < cc_a', 'cc': 'cc_r >= cc_a'}
            if c in fast:
                return fast[c]
        return f'icc_test(C, {x.cond})'

    def goto(self, r, end, a, labels):
        """Transfer control to guest address a."""
        if r <= a < end and a in labels:
            return f'goto L_{a:x};'
        return f'{{ C->w = w; return TAIL({self.P(a)}); }}'

    def emit_region(self, r, o, decl):
        end = self.region_end(r)
        reach = self.reach.get(r, {})
        labels = self.labels[r]
        entries = sorted(self.entries[r])
        if not entries:
            return 0
        fn = f'F_{r:x}'
        decl.append(fn)
        names = self.img.names.get(r, [])
        ov = self.overrides.get(r)
        if ov:
            # replaced by a native implementation in the runtime (a fixed library routine)
            o.append(f'/* region {r:#x} {" ".join(names[:3])}: replaced by native {ov} */')
            o.append(f'uint32_t {fn}(CPU *C, uint32_t ep) {{ (void)ep; return CALL_IMPORT(C, {json.dumps(ov)}); }}')
            o.append('')
            return 1
        o.append(f'/* region {r:#x}..{end:#x} {" ".join(names[:3])} */')
        o.append(f'uint32_t {fn}(CPU *C, uint32_t ep) {{')
        o.append('  uint32_t *w = C->w; uint32_t cc_a = 0, cc_b = 0, cc_r = 0; uint32_t r_; (void)cc_a; (void)cc_b; (void)cc_r; (void)r_;')
        o.append(' dispatch:')
        if self.img.module:
            o.append(f'  switch (ep - {self.P(r)}) {{')
            for e in entries:
                o.append(f'  case {hx(e - r)}: goto L_{e:x};')
        else:
            o.append('  switch (ep - P(0u)) {')
            for e in entries:
                o.append(f'  case {hx(e)}: goto L_{e:x};')
        o.append('  default: C->w = w; return rt_tail_miss(C, ep, ' + self.P(r) + ');')
        o.append('  }')
        addrs = sorted(a for a, role in reach.items() if role == 's')
        prev_falls = None
        cc = {}
        n = 0
        for idx, a in enumerate(addrs):
            if prev_falls is not None and prev_falls != a:
                o.append('  ' + self.goto(r, end, prev_falls, labels))
                prev_falls = None
            if a in labels or a in self.entries[r]:
                o.append(f' L_{a:x}:')
                o.append(f'  C->pc = {self.P(a)};')
                cc = {}
                if a in self.safepoints or a in self.func_syms or a in self.call_targets:
                    o.append(f'  POLL({self.P(a)});')
                if a in self.hooks:
                    h = self.hooks[a]
                    o.append(f'  {{ extern void {h}(CPU *, uint32_t); C->w = w; {h}(C, {self.P(a)}); w = C->w; }}')
            x = self.insn(a)
            n += 1
            if x is None or not x.valid or x.kind == 'unimp':
                o.append(f'  C->w = w; return rt_illegal(C, {self.P(a)}, {hx(x.word if x else 0)});')
                prev_falls = None
                continue
            if not x.cti:
                if x.kind == 'ticc':
                    t = f'(({self.R(x.rs1)} + {hx(x.imm) if x.i else self.R(x.rs2)}) & 0x7f)'
                    cond = '1' if x.cond == 8 else self.cond_expr(x, cc)
                    o.append(f'  if ({cond}) {{ C->w = w; r_ = rt_trap(C, {t}, {self.P(a)}); w = C->w; '
                             f'if (r_ != {self.P(a + 4)}) return r_; }}')
                    cc = {}
                    prev_falls = a + 4
                    if a + 4 >= end:
                        o.append('  ' + self.goto(r, end, a + 4, labels))
                        prev_falls = None
                    continue
                o.append('  ' + self.gen_insn_text(x, cc))
                prev_falls = a + 4
                if a + 4 >= end:
                    o.append('  ' + self.goto(r, end, a + 4, labels))
                    prev_falls = None
                continue
            o.append('  ' + self.gen_cti(r, end, x, labels, cc))
            cc = {}
            prev_falls = None
            if x.kind in ('bicc', 'fbfcc') and x.cond != 8:
                prev_falls = a + 8
                if a + 8 >= end or (a + 8) not in reach:
                    o.append('  ' + self.goto(r, end, a + 8, labels))
                    prev_falls = None
        if prev_falls is not None:
            o.append('  ' + self.goto(r, end, prev_falls, labels))
        o.append('}')
        o.append('')
        return n

    def gen_insn_text(self, x, cc):
        o = []
        self.gen_simple(x, o, cc)
        return ' '.join(o) + f'  /* {x.pc:x} {x.name} */'

    def delay_text(self, x):
        d = self.insn(x.pc + 4)
        if d is None:
            return f'C->w = w; return rt_illegal(C, {self.P(x.pc + 4)}, 0);'
        if not d.valid or d.kind == 'unimp':
            return f'C->w = w; return rt_illegal(C, {self.P(x.pc + 4)}, {hx(d.word)});'
        if d.cti:
            return f'C->w = w; return rt_dcti(C, {self.P(x.pc)});'
        if d.kind == 'ticc':
            t = f'(({self.R(d.rs1)} + {hx(d.imm) if d.i else self.R(d.rs2)}) & 0x7f)'
            return f'{{ C->w = w; r_ = rt_trap(C, {t}, {self.P(d.pc)}); w = C->w; (void)r_; }}'
        dummy = {}
        return self.gen_insn_text(d, dummy)

    def call_tail(self, r, end, x, labels, target_expr, direct):
        """Code after the call's delay slot: invoke callee, check continuation."""
        pc = x.pc
        k = [f'C->w = w; r_ = {direct if direct else f"rt_call(C, {target_expr})"}; w = C->w;']
        c8 = pc + 8
        k.append(f'if (r_ == {self.P(c8)}) {self.goto(r, end, c8, labels)}')
        nx = self.insn(c8)
        if nx is not None and nx.kind == 'unimp':
            k.append(f'if (r_ == {self.P(pc + 12)}) {self.goto(r, end, pc + 12, labels)}')
        k.append('return r_;')
        return ' '.join(k)

    def gen_cti(self, r, end, x, labels, cc):
        pc = x.pc
        D = self.delay_text(x)
        if x.kind == 'call' and pc in self.img.relocs:
            te = f'({self.P(pc)} + (LD32({self.P(pc)}) << 2))'
            r_ = self.img.relocs[pc]
            return (f'{{ w[7] = {self.P(pc)}; {D} {self.call_tail(r, end, x, labels, te, None)} }}'
                    f'  /* {pc:x} call {r_[2]} */')
        if x.kind == 'call':
            t = x.target
            if self.is_import(t):
                name = self.img.imports.get(t, f'plt_{t:x}')
                direct = f'CALL_IMPORT(C, {json.dumps(name)})'
                return f'{{ w[7] = {self.P(pc)}; {D} {self.call_tail(r, end, x, labels, None, direct)} }}  /* call {name} */'
            tr = self.region_of(t) if self.img.in_text(t) else None
            if tr is not None and t in self.entries.get(tr, ()) and tr in self.emitted_regions:
                direct = f'CALL_DIRECT(C, F_{tr:x}, {self.P(t)})'
            else:
                direct = None
            nm = self.img.names.get(t, [''])[0]
            return (f'{{ w[7] = {self.P(pc)}; {D} {self.call_tail(r, end, x, labels, self.P(t), direct)} }}'
                    f'  /* {pc:x} call {nm or hex(t)} */')
        if x.kind == 'jmpl':
            t = f'({self.R(x.rs1)} + {self.op2(x)})'
            pre = f'uint32_t t_ = {t}; '
            if x.rd != 0:
                pre += self.set_r(x.rd, self.P(pc)) + ' '
            if x.rd == 15:
                return f'{{ {pre}{D} {self.call_tail(r, end, x, labels, "t_", None)} }}  /* {pc:x} call indirect */'
            if x.rd == 0 and x.is_ret():
                return f'{{ {pre}{D} C->w = w; return t_; }}  /* {pc:x} {"ret" if x.rs1 == 31 else "retl"} */'
            if x.rd == 0:
                return f'{{ {pre}{D} ep = t_; goto dispatch; }}  /* {pc:x} jmp */'
            return f'{{ {pre}{D} C->w = w; return t_; }}  /* {pc:x} jmpl link r{x.rd} */'
        # branches
        if pc in self.img.relocs:
            te = f'({self.P(pc)} + ((uint32_t)((int32_t)(LD32({self.P(pc)}) << 10) >> 10) << 2))'
            jmp = '{ C->w = w; return TAIL(t_); }'
            if x.cond == 8:
                return f'{{ uint32_t t_ = {te}; {"" if x.annul else D} {jmp} }}  /* {pc:x} reloc ba */'
            cond = self.cond_expr(x, cc)
            if x.annul:
                return f'if ({cond}) {{ uint32_t t_ = {te}; {D} {jmp} }}  /* {pc:x} reloc branch */'
            return f'{{ int c_ = {cond}; uint32_t t_ = {te}; {D} if (c_) {jmp} }}  /* {pc:x} reloc branch */'
        T = x.target
        if x.cond == 8:   # ba
            if x.annul:
                return self.goto(r, end, T, labels) + f'  /* {pc:x} ba,a */'
            return f'{{ {D} {self.goto(r, end, T, labels)} }}  /* {pc:x} ba */'
        if x.cond == 0:   # bn
            if x.annul:
                return f'/* {pc:x} bn,a */'
            return f'{{ {D} }}  /* {pc:x} bn */'
        cond = self.cond_expr(x, cc)
        if x.annul:
            return f'if ({cond}) {{ {D} {self.goto(r, end, T, labels)} }}  /* {pc:x} {x.name},a */'
        return f'{{ int c_ = {cond}; {D} if (c_) {self.goto(r, end, T, labels)} }}  /* {pc:x} {x.name} */'

    # ------------------------------------------------------------------ driver
    def emit(self, outdir, max_per_file=40000, module=None):
        self.module = module
        os.makedirs(outdir, exist_ok=True)
        regions = [r for r in self.starts if self.entries.get(r)]
        self.emitted_regions = set(regions)
        files = []
        decls = []
        buf, cnt, fno = [], 0, 0
        total = 0

        def flush():
            nonlocal buf, cnt, fno
            if not buf:
                return
            p = os.path.join(outdir, f'f{fno:04d}.c')
            hdr = '#include "cpu.h"\n#include "decls.h"\n' + ('#include "modhdr.h"\n' if self.img.module else '')
            write_if_changed(p, hdr + '\n' + '\n'.join(buf))
            files.append(p)
            buf, cnt = [], 0
            fno += 1

        for r in regions:
            o = []
            n = self.emit_region(r, o, decls)
            total += n
            buf.extend(o)
            cnt += n
            if cnt >= max_per_file:
                flush()
        flush()
        write_if_changed(os.path.join(outdir, 'decls.h'), ''.join(f'uint32_t {d}(CPU *C, uint32_t ep);\n' for d in decls))
        # entry table (sorted by address) for runtime dispatch
        import io
        f = io.StringIO()
        if self.img.module:
            write_if_changed(os.path.join(outdir, 'modhdr.h'), MODHDR)
            f.write('#include "cpu.h"\n#include "decls.h"\n#include "modhdr.h"\n')
            f.write('uint32_t MODSEC[256];\n')
            ents = sorted((e, r) for r in regions for e in self.entries[r])
            f.write('static const struct rt_entry mod_tab[] = {\n')
            for e, r in ents:
                f.write(f'  {{{hx(e)}, F_{r:x}}},\n')
            f.write('};\n')
            syms = sorted((v, x) for v, names0 in self.img.names.items() for x in names0)
            f.write('static const struct rt_sym mod_syms[] = {\n')
            for v, n in syms:
                f.write(f'  {{{hx(v)}, {json.dumps(n)}}},\n')
            f.write('  {0, 0}};\n')
            f.write('__attribute__((visibility("default"))) const struct rt_modinfo gvx_module = {\n'
                    f'  RT_MODINFO_MAGIC, 1, {len(ents)}, mod_tab, {len(syms)}, mod_syms, MODSEC, '
                    f'{json.dumps(os.path.basename(self.img.path))}}};\n')
            write_if_changed(os.path.join(outdir, 'table.c'), f.getvalue())
            self.log(f'  emitted {total} instructions in {len(regions)} regions across {len(files)} C files')
            if self.warnings:
                self.log(f'  warnings: {dict(self.warnings)}')
            return files
        if True:
            f.write('#include "cpu.h"\n#include "decls.h"\n')
            ents = sorted((e, r) for r in regions for e in self.entries[r])
            f.write(f'const uint32_t rt_ntab = {len(ents)};\n')
            f.write('const struct rt_entry rt_tab[] = {\n')
            for e, r in ents:
                f.write(f'  {{{hx(e)}, F_{r:x}}},\n')
            f.write('};\n')
            # dynamic imports (PLT entry -> name) and copy-relocated data
            imps = sorted(self.img.imports.items())
            f.write(f'const uint32_t rt_nimp = {len(imps)};\n')
            f.write('const struct { uint32_t pc; const char *name; } rt_imps[] = {\n')
            for a, n in imps:
                f.write(f'  {{{hx(a)}, {json.dumps(n)}}},\n')
            f.write('  {0, 0}};\n')
            copies = []
            e = self.img.elf
            rb = e.by_name.get('.rela.bss')
            dsyms = e.symbols(SHT_DYNSYM) if e.by_name.get('.dynsym') else []
            if rb is not None:
                for off, typ, si, add in e.relocs(rb):
                    if typ == 19:
                        copies.append((off, dsyms[si].size, dsyms[si].name))
            for y in dsyms:
                if y.name == 'errno' and y.shndx not in (0,) and not any(c[2] == 'errno' for c in copies):
                    copies.append((y.value, y.size, 'errno'))
            f.write(f'const uint32_t rt_ncopy = {len(copies)};\n')
            f.write('const struct { uint32_t addr, size; const char *name; } rt_copies[] = {\n')
            for a, sz, n in copies:
                f.write(f'  {{{hx(a)}, {sz}u, {json.dumps(n)}}},\n')
            f.write('  {0, 0, 0}};\n')
            # symbol names for diagnostics
            syms = sorted((v, x) for v, names0 in self.img.names.items() for x in names0)
            f.write(f'const uint32_t rt_nsym = {len(syms)};\n')
            f.write('const struct rt_sym rt_syms[] = {\n')
            for v, n in syms:
                f.write(f'  {{{hx(v)}, {json.dumps(n)}}},\n')
            f.write('};\n')
        write_if_changed(os.path.join(outdir, 'table.c'), f.getvalue())
        self.log(f'  emitted {total} instructions in {len(regions)} regions across {len(files)} C files')
        if self.warnings:
            self.log(f'  warnings: {dict(self.warnings)}')
        return files


# Guest library routines replaced by native implementations (bug fixes), applied when the
# symbol is present: {symbol: (thunk name, required string in the image)}
OVERRIDES = {
    # FLEXlm 2.x expiration-date check: 2-digit years after 1999 read as 19xx (Y2K)
    'l_date': ('flexlm_l_date', b'%d-%[^-]-%d'),
    # GVX license broker grace fallback: same behaviour, but logged
    'timeStamp': ('gvx_timeStamp', b'GVX_demo'),
    # PCR shutdown retries retryable errors behind output-readiness.  A command-channel
    # peer that stops draining can therefore suspend logout forever; shutdown is only a
    # best-effort flush before close and must not become a rendezvous.
    'XR_Shutdown': ('pcr_XR_Shutdown', b'Portable Common Runtime'),
}


def auto_overrides(img, t):
    if img.module:
        return
    data = img.elf.data
    for y in img.syms:
        ov = OVERRIDES.get(y.name)
        if ov and y.type == STT_FUNC and ov[1] in data and y.value in t.entries.get(y.value, ()):
            t.overrides[y.value] = ov[0]
            print(f'  override {y.name} at {y.value:#x} -> native {ov[0]}')


def auto_hooks(img, t):
    """Runtime hooks PCR needs: register translated modules once XR_ILElfRelocate succeeded."""
    if img.module:
        return
    syms = {y.name: y for y in img.syms if y.name}
    # license broker: log each FLEXlm checkout made by do_checkout
    dc, lc = syms.get('do_checkout'), syms.get('lm_checkout')
    if dc and lc:
        for a in range(dc.value, dc.value + dc.size, 4):
            x = t.insn(a)
            if x is not None and x.kind == 'call' and x.target == lc.value:
                # the first checkout in do_checkout probes for the GVX_demo feature
                h = 'rt_hook_lm_checkout' if any(v.startswith('rt_hook_lm_checkout') for v in t.hooks.values()) \
                    else 'rt_hook_lm_checkout_demo'
                t.hooks[a + 8] = h
                print(f'  hook {h} at {a + 8:#x}')
    f, r = syms.get('PCR_ILRdrADotOutImpl_Load'), syms.get('PCR_ILRdrADotOutImpl_ProcessRelocs')
    if f and r:
        for a in range(f.value, f.value + f.size, 4):
            x = t.insn(a)
            if x is not None and x.kind == 'call' and x.target == r.value:
                t.hooks[a + 8] = 'rt_hook_aout_loaded'
                print(f'  hook rt_hook_aout_loaded at {a + 8:#x}')
    f = syms.get('PCR_ILRdrADotOutImpl_Load')
    if f:
        t.hooks[f.value] = 'rt_hook_aout_load_entry'
        print(f'  hook rt_hook_aout_load_entry at {f.value:#x}')

    f, r = syms.get('XR_IncrementalLoadELF'), syms.get('XR_ILElfRelocate')
    if not f or not r:
        return
    for a in range(f.value, f.value + f.size, 4):
        x = t.insn(a)
        if x is not None and x.kind == 'call' and x.target == r.value:
            t.hooks[a + 8] = 'rt_hook_il_loaded'
            print(f'  hook rt_hook_il_loaded at {a + 8:#x} (after XR_ILElfRelocate)')


MODHDR = r"""/* generated: per-module address mapping for a relocatable translated by sparc2c */
#undef P
extern uint32_t MODSEC[256];
#define P(x) (MODSEC[(uint32_t)(x) >> 24] + ((uint32_t)(x) & 0xffffffu))
#define RIMM13(p) ((uint32_t)((int32_t)(LD32(p) << 19) >> 19))
#define RT_MODINFO_MAGIC 0x47565831u
struct rt_modinfo { uint32_t magic, version, ntab; const struct rt_entry *tab; uint32_t nsym;
                    const struct rt_sym *syms; uint32_t *secbase; const char *name; };
extern const struct rt_modinfo gvx_module;
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('elf')
    ap.add_argument('outdir')
    ap.add_argument('--max-per-file', type=int, default=40000)
    ap.add_argument('--object', action='store_true', help='relocatable module (PCR incremental load)')
    ap.add_argument('--hook', action='append', default=[], help='ADDR:function called at a labelled address')
    a = ap.parse_args()
    img = ObjImage(a.elf) if a.object else Image(a.elf)
    t = Translator(img)
    for h in a.hook:
        ad, fn = h.split(':')
        t.hooks[int(ad, 16)] = fn
    auto_hooks(img, t)
    print(f'translating {a.elf}: {len(t.starts)} region starts, {len(img.imports)} imports')
    t.analyze()
    auto_overrides(img, t)
    t.emit(a.outdir, a.max_per_file)
    if a.object:
        return
    meta = {'elf': os.path.abspath(a.elf), 'entry': img.elf.e_entry,
            'imports': {str(k): v for k, v in img.imports.items()},
            'needed': img.elf.needed() if img.elf.by_name.get('.dynamic') else []}
    json.dump(meta, open(os.path.join(a.outdir, 'meta.json'), 'w'), indent=1)


if __name__ == '__main__':
    main()
