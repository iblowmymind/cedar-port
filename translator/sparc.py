"""SPARC V8 instruction decoder (user-mode subset + FPU) for the static translator."""

BICC = ['n', 'e', 'le', 'l', 'leu', 'cs', 'neg', 'vs', 'a', 'ne', 'g', 'ge', 'gu', 'cc', 'pos', 'vc']
FBCC = ['n', 'ne', 'lg', 'ul', 'l', 'ug', 'g', 'u', 'a', 'e', 'ue', 'ge', 'uge', 'le', 'ule', 'o']

ALU = {0x00: 'add', 0x01: 'and', 0x02: 'or', 0x03: 'xor', 0x04: 'sub', 0x05: 'andn', 0x06: 'orn',
       0x07: 'xnor', 0x08: 'addx', 0x0a: 'umul', 0x0b: 'smul', 0x0c: 'subx', 0x0e: 'udiv',
       0x0f: 'sdiv', 0x10: 'addcc', 0x11: 'andcc', 0x12: 'orcc', 0x13: 'xorcc', 0x14: 'subcc',
       0x15: 'andncc', 0x16: 'orncc', 0x17: 'xnorcc', 0x18: 'addxcc', 0x1a: 'umulcc',
       0x1b: 'smulcc', 0x1c: 'subxcc', 0x1e: 'udivcc', 0x1f: 'sdivcc', 0x20: 'taddcc',
       0x21: 'tsubcc', 0x22: 'taddcctv', 0x23: 'tsubcctv', 0x24: 'mulscc', 0x25: 'sll',
       0x26: 'srl', 0x27: 'sra', 0x28: 'rdasr', 0x29: 'rdpsr', 0x2a: 'rdwim', 0x2b: 'rdtbr',
       0x30: 'wrasr', 0x31: 'wrpsr', 0x32: 'wrwim', 0x33: 'wrtbr', 0x34: 'fpop1', 0x35: 'fpop2',
       0x38: 'jmpl', 0x39: 'rett', 0x3a: 'ticc', 0x3b: 'flush', 0x3c: 'save', 0x3d: 'restore'}

MEM = {0x00: 'ld', 0x01: 'ldub', 0x02: 'lduh', 0x03: 'ldd', 0x04: 'st', 0x05: 'stb', 0x06: 'sth',
       0x07: 'std', 0x09: 'ldsb', 0x0a: 'ldsh', 0x0d: 'ldstub', 0x0f: 'swap', 0x20: 'ldf',
       0x21: 'ldfsr', 0x23: 'lddf', 0x24: 'stf', 0x25: 'stfsr', 0x27: 'stdf'}

FPOP1 = {0x01: 'fmovs', 0x02: 'fmovd', 0x05: 'fnegs', 0x06: 'fnegd', 0x09: 'fabss', 0x0a: 'fabsd',
         0x29: 'fsqrts', 0x2a: 'fsqrtd', 0x2b: 'fsqrtq', 0x41: 'fadds', 0x42: 'faddd', 0x43: 'faddq',
         0x45: 'fsubs', 0x46: 'fsubd', 0x47: 'fsubq', 0x49: 'fmuls', 0x4a: 'fmuld', 0x4b: 'fmulq',
         0x4d: 'fdivs', 0x4e: 'fdivd', 0x4f: 'fdivq', 0x69: 'fsmuld', 0x6e: 'fdmulq', 0xc4: 'fitos',
         0xc6: 'fdtos', 0xc7: 'fqtos', 0xc8: 'fitod', 0xc9: 'fstod', 0xcb: 'fqtod', 0xcc: 'fitoq',
         0xcd: 'fstoq', 0xce: 'fdtoq', 0xd1: 'fstoi', 0xd2: 'fdtoi', 0xd3: 'fqtoi'}
FPOP2 = {0x51: 'fcmps', 0x52: 'fcmpd', 0x53: 'fcmpq', 0x55: 'fcmpes', 0x56: 'fcmped', 0x57: 'fcmpeq'}


def sext(v, bits):
    m = 1 << (bits - 1)
    return (v & (m - 1)) - (v & m)


class Insn:
    __slots__ = ('pc', 'word', 'kind', 'name', 'rd', 'rs1', 'rs2', 'i', 'imm', 'cond', 'annul',
                 'target', 'opf', 'cti', 'valid')

    def __init__(self, pc, w):
        self.pc = pc
        self.word = w
        self.cti = False      # control transfer with delay slot
        self.valid = True
        self.target = None
        self.cond = None
        self.annul = False
        self.rd = (w >> 25) & 31
        self.rs1 = (w >> 14) & 31
        self.rs2 = w & 31
        self.i = (w >> 13) & 1
        self.imm = sext(w & 0x1fff, 13)
        self.opf = (w >> 5) & 0x1ff
        op = w >> 30
        if op == 1:
            self.kind = 'call'
            self.name = 'call'
            self.target = (pc + (sext(w & 0x3fffffff, 30) << 2)) & 0xffffffff
            self.cti = True
        elif op == 0:
            op2 = (w >> 22) & 7
            if op2 == 4:
                self.kind = 'sethi'
                self.name = 'nop' if (self.rd == 0 and (w & 0x3fffff) == 0) else 'sethi'
                self.imm = (w & 0x3fffff) << 10
            elif op2 in (2, 6):
                self.kind = 'bicc' if op2 == 2 else 'fbfcc'
                self.cond = (w >> 25) & 15
                self.annul = bool((w >> 29) & 1)
                self.target = (pc + (sext(w & 0x3fffff, 22) << 2)) & 0xffffffff
                self.name = ('b' if op2 == 2 else 'fb') + (BICC if op2 == 2 else FBCC)[self.cond]
                self.cti = True
                if self.cond == 0 and not self.annul:
                    # bn / fbn without annul: the delay slot executes and flow continues at
                    # pc+8, i.e. exactly a no-op (also how data words in .text decode)
                    self.kind = 'nop'
                    self.cti = False
            elif op2 == 0:
                self.kind = 'unimp'
                self.name = 'unimp'
                self.imm = w & 0x3fffff
            else:
                self.kind = 'illegal'
                self.name = f'op0_{op2}'
                self.valid = False
        elif op == 2:
            op3 = (w >> 19) & 0x3f
            n = ALU.get(op3)
            self.kind = 'alu'
            self.name = n or f'op2_{op3:#x}'
            if n is None or n in ('rdpsr', 'rdwim', 'rdtbr', 'wrpsr', 'wrwim', 'wrtbr', 'rett'):
                self.valid = False
                self.kind = 'illegal'
            elif n == 'rdasr' and self.rs1 not in (0, 15):
                self.valid = False   # only %y (and stbar encoding rs1=15,rd=0)
                self.kind = 'illegal'
            elif n == 'wrasr' and self.rd != 0:
                self.valid = False
                self.kind = 'illegal'
            elif n == 'jmpl':
                self.kind = 'jmpl'
                self.cti = True
            elif n == 'ticc':
                self.kind = 'ticc'
                self.cond = (w >> 25) & 15
                self.imm = w & 0x7f if self.i else 0
            elif n == 'fpop1':
                self.kind = 'fpop'
                self.name = FPOP1.get(self.opf, f'fpop1_{self.opf:#x}')
                if self.opf not in FPOP1:
                    self.valid = False
                    self.kind = 'illegal'
            elif n == 'fpop2':
                self.kind = 'fpop'
                self.name = FPOP2.get(self.opf, f'fpop2_{self.opf:#x}')
                if self.opf not in FPOP2:
                    self.valid = False
                    self.kind = 'illegal'
        else:
            op3 = (w >> 19) & 0x3f
            n = MEM.get(op3)
            self.kind = 'mem'
            self.name = n or f'op3_{op3:#x}'
            if n is None:
                self.valid = False
                self.kind = 'illegal'

    # --- helpers
    def is_ret(self):
        return self.kind == 'jmpl' and self.rd == 0 and self.i and self.imm in (8, 12) and self.rs1 in (31, 15)

    def falls_through(self):
        """Can execution continue at pc+4 (ignoring CTI couples)?"""
        if self.kind == 'unimp' or self.kind == 'illegal':
            return False
        return True

    def __repr__(self):
        return f'{self.pc:08x}: {self.word:08x} {self.name}'


def decode_words(base, data):
    import struct
    n = len(data) // 4
    ws = struct.unpack(f'>{n}I', data[:n * 4])
    return [Insn(base + 4 * k, w) for k, w in enumerate(ws)]
