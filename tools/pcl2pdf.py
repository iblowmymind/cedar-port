#!/usr/bin/env python3
"""
pcl2pdf.py IN.pcl OUT.pdf [--paper letter|a4|legal|...] - render the PCL 5 that
GlobalView's Local Printing sends to an HP LaserJet into a PDF.

Local Printing formats a document with the Interpress printer fonts installed in the Local
Printer icon and drives the printer directly: for a LaserJet it downloads bitmap soft
fonts and prints text with them, and sends graphics as raster blocks.  This interpreter
covers what such a driver uses:

  ESC E, ESC &l#A (page size), ESC &l#O (orientation), ESC &l#E/F (margins, ignored),
  ESC &u#D / ESC *t#R (resolution), ESC *p#X/#Y, ESC &a#H/#V/#C/#R (cursor),
  ESC *r#A/B/C/F/S/T, ESC *b#M (compression 0,1,2,3,9), ESC *b#W (row), ESC *b#Y,
  ESC *c#A/B/H/V/P (rectangles: rules and fills), ESC *c#D, ESC (s#W / ESC )s#W
  (soft font header and character download, bitmap format), ESC (#X / ESC )#X
  (select font by id), SO/SI, CR, LF, FF, BS, HT, printable characters,
  ESC &k#H (HMI), ESC &l#C (VMI), ESC &l#D (lines per inch).
Unknown escape sequences are parsed and skipped.

Pages are rendered as 1-bit images at 300 dpi (the PCL unit) and written as a PDF with one
Flate-compressed image per page, at the job's paper size (or --paper).
"""
import re, struct, sys, zlib

PAPER = {   # PCL page size code -> (width, height) in 1/300 inch, and name
    1: (2175, 3150, 'executive'), 2: (2550, 3300, 'letter'), 3: (2550, 4200, 'legal'),
    6: (3300, 5100, 'ledger'), 26: (2480, 3507, 'a4'), 27: (3507, 4960, 'a3'),
    25: (1748, 2480, 'a5'), 45: (2149, 3035, 'b5'), 80: (1162, 2250, 'monarch'),
    81: (1237, 2850, 'com10'), 90: (1299, 2598, 'dl'), 91: (1913, 2704, 'c5'),
}
BYNAME = {v[2]: k for k, v in PAPER.items()}


class Page:
    def __init__(self, w, h):
        self.w, self.h = w, h
        self.stride = (w + 7) // 8
        self.bits = bytearray(self.stride * h)
        self.marked = False

    def put_row(self, x, y, row, nbits, scale=1):
        """OR a 1-bit row (bytes, MSB first) at (x, y); scale > 1 replicates pixels"""
        if y < 0 or y >= self.h:
            return
        base = y * self.stride
        bits = self.bits
        if scale == 1 and x % 8 == 0 and x >= 0:
            off = base + x // 8
            n = min(len(row), self.stride - x // 8, (nbits + 7) // 8)
            for i in range(max(n, 0)):
                if row[i]:
                    bits[off + i] |= row[i]
                    self.marked = True
            return
        for i in range(nbits):
            if row[i >> 3] & (0x80 >> (i & 7)):
                for k in range(scale):
                    px = x + i * scale + k
                    if 0 <= px < self.w:
                        bits[base + (px >> 3)] |= 0x80 >> (px & 7)
                        self.marked = True

    def fill(self, x, y, w, h, pattern=None):
        x0, y0 = max(0, x), max(0, y)
        x1, y1 = min(self.w, x + w), min(self.h, y + h)
        for yy in range(y0, y1):
            base = yy * self.stride
            for xx in range(x0, x1):
                if pattern is None or pattern(xx, yy):
                    self.bits[base + (xx >> 3)] |= 0x80 >> (xx & 7)
        if x1 > x0 and y1 > y0:
            self.marked = True


class Font:
    def __init__(self):
        self.chars = {}        # code -> (left, top, width, height, delta_x, rows)
        self.height = 0
        self.spacing = 0       # 0 fixed, 1 proportional
        self.pitch = 0
        self.baseline = 0


class PCL:
    def __init__(self, paper_code=2):
        self.paper = paper_code
        self.orient = 0
        self.pages = []
        self.page = None
        self.res = 75                 # raster resolution
        self.x = self.y = 0           # cursor, 1/300 inch
        self.raster_on = False
        self.raster_x = 0
        self.raster_y = 0
        self.raster_left = 0
        self.raster_width = None
        self.compress = 0
        self.seed = b''
        self.fonts = {}
        self.font_id = 0              # current download id
        self.char_code = 0
        self.primary = None
        self.secondary = None
        self.shift = False
        self.hmi = 30                 # 10 cpi
        self.vmi = 50                 # 6 lpi
        self.rect_w = self.rect_h = 0
        self.top_margin = 150         # 1/2 inch (PCL default: top margin 1/2", text from 3/4")
        self.y = self.top_margin
        self.pattern_id = 0

    # pages -------------------------------------------------------------------
    def dims(self):
        w, h, _ = PAPER.get(self.paper, PAPER[2])
        return (h, w) if self.orient & 1 else (w, h)

    def cur(self):
        if self.page is None:
            self.page = Page(*self.dims())
        return self.page

    def eject(self, force=False):
        if self.page is not None and (self.page.marked or force):
            self.pages.append((self.page, self.paper, self.orient))
        self.page = None
        self.x = 0
        self.y = self.top_margin

    # raster ------------------------------------------------------------------
    def raster_row(self, data):
        scale = max(1, 300 // self.res)
        row = self.decode_row(data)
        if self.raster_width is not None:
            nbits = min(len(row) * 8, self.raster_width)
        else:
            nbits = len(row) * 8
        self.cur().put_row(self.raster_left, self.raster_y, row, nbits, scale)
        for k in range(1, scale):
            self.cur().put_row(self.raster_left, self.raster_y + k, row, nbits, scale)
        self.raster_y += scale
        self.y = self.raster_y

    def decode_row(self, d):
        m = self.compress
        if m == 0:
            out = bytes(d)
        elif m == 1:     # run length: count, byte
            o = bytearray()
            for i in range(0, len(d) - 1, 2):
                o += bytes([d[i + 1]]) * (d[i] + 1)
            out = bytes(o)
        elif m == 2:     # TIFF packbits
            o = bytearray(); i = 0
            while i < len(d):
                c = d[i]; i += 1
                if c < 128:
                    o += d[i:i + c + 1]; i += c + 1
                elif c > 128:
                    if i < len(d):
                        o += bytes([d[i]]) * (257 - c)
                    i += 1
            out = bytes(o)
        elif m in (3, 9):   # delta row (9: with run-length replacement)
            o = bytearray(self.seed)
            i = 0; pos = 0
            while i < len(d):
                cmd = d[i]; i += 1
                if m == 3:
                    cnt = (cmd >> 5) + 1
                    off = cmd & 31
                    if off == 31:
                        while i < len(d):
                            off += d[i]; i += 1
                            if d[i - 1] != 255:
                                break
                    pos += off
                    rep = d[i:i + cnt]; i += cnt
                    if len(o) < pos + cnt:
                        o += bytes(pos + cnt - len(o))
                    o[pos:pos + cnt] = rep
                    pos += cnt
                else:
                    comp = cmd >> 7
                    if comp == 0:
                        off = (cmd >> 3) & 15; cnt = (cmd & 7) + 1
                        ext_off, ext_cnt = off == 15, cnt == 8
                    else:
                        off = (cmd >> 5) & 3; cnt = (cmd & 31) + 2
                        ext_off, ext_cnt = off == 3, cnt == 33
                    if ext_off:
                        while i < len(d):
                            off += d[i]; i += 1
                            if d[i - 1] != 255:
                                break
                    if ext_cnt:
                        while i < len(d):
                            cnt += d[i]; i += 1
                            if d[i - 1] != 255:
                                break
                    pos += off
                    if comp == 0:
                        rep = d[i:i + cnt]; i += cnt
                    else:
                        rep = bytes([d[i]]) * cnt if i < len(d) else b''; i += 1
                    if len(o) < pos + len(rep):
                        o += bytes(pos + len(rep) - len(o))
                    o[pos:pos + len(rep)] = rep
                    pos += len(rep)
            out = bytes(o)
        else:
            out = bytes(d)
        self.seed = out
        return out

    # fonts and text ------------------------------------------------------------
    def font_header(self, data):
        f = self.fonts.setdefault(self.font_id, Font())
        if len(data) >= 26:
            f.baseline = struct.unpack('>H', data[6:8])[0]
            f.spacing = data[13]
            f.pitch = struct.unpack('>H', data[16:18])[0]
            f.height = struct.unpack('>H', data[18:20])[0]
        if self.primary is None:
            self.primary = self.font_id

    def char_download(self, data):
        f = self.fonts.setdefault(self.font_id, Font())
        if len(data) < 16 or data[0] != 4:      # bitmap characters only
            return
        if data[1] != 0:   # continuation block: append to the last character's raster
            return
        left, top, w, h = struct.unpack('>hhHH', data[6:14])
        dx = struct.unpack('>h', data[14:16])[0]
        f.chars[self.char_code] = (left, top, w, h, dx, data[16:])

    def text(self, code):
        fid = self.secondary if self.shift and self.secondary is not None else self.primary
        f = self.fonts.get(fid)
        if f is None or code not in f.chars:
            self.x += self.hmi
            return
        left, top, w, h, dx, rows = f.chars[code]
        stride = (w + 7) // 8
        pg = self.cur()
        for r in range(h):
            row = rows[r * stride:(r + 1) * stride]
            if len(row) < stride:
                break
            pg.put_row(self.x + left, self.y - top + r, row, w)
        self.x += (dx // 4) if dx else self.hmi   # delta x is in quarter dots

    # parameter commands ------------------------------------------------------
    def param(self, pc, gc, val, term, data):
        v = val
        iv = int(float(v)) if v not in ('', '+', '-') else 0
        rel = v[:1] in ('+', '-')
        key = pc + gc + term.lower()
        if key == '&la':
            self.eject(); self.paper = iv
        elif key == '&lo':
            self.eject(); self.orient = iv
        elif key == '&lh':      # paper source; 0 ejects the current page
            if iv == 0:
                self.eject()
        elif key == '&ag':      # duplex page side: 1 front, 2 back (both start a new page)
            if iv:
                self.eject()
        elif key == '&le':      # top margin in lines
            self.top_margin = iv * self.vmi
        elif key in ('*tr', '&ud'):
            if key == '*tr':
                self.res = iv or 75
        elif key == '*px':
            self.x = self.x + iv if rel else iv
        elif key == '*py':
            self.y = self.y + iv if rel else iv
        elif key == '&ah':      # decipoints
            d = int(float(v) * 300 / 720)
            self.x = self.x + d if rel else d
        elif key == '&av':
            d = int(float(v) * 300 / 720)
            self.y = self.y + d if rel else d
        elif key == '&ac':      # columns
            self.x = (self.x if rel else 0) + int(float(v) * self.hmi)
        elif key == '&ar':      # rows
            self.y = (self.y if rel else self.top_margin) + int(float(v) * self.vmi)
        elif key == '&kh':      # HMI in 1/120 inch
            self.hmi = int(float(v) * 300 / 120)
        elif key == '&lc':      # VMI in 1/48 inch
            self.vmi = int(float(v) * 300 / 48)
        elif key == '&ld':
            if iv:
                self.vmi = 300 // iv
        elif key == '*ra':
            self.raster_on = True
            self.raster_left = self.x if iv == 1 else 0
            self.raster_y = self.y
            self.seed = b''
        elif key in ('*rb', '*rc'):
            self.raster_on = False
            self.seed = b''
            if key == '*rc':
                self.compress = 0
        elif key == '*rs':
            self.raster_width = iv
        elif key == '*rt':
            pass
        elif key == '*bm':
            self.compress = iv
        elif key in ('*bw', '*bv'):
            if not self.raster_on:
                self.raster_on = True
                self.raster_left = 0
                self.raster_y = self.y
            self.raster_row(data)
        elif key == '*by':
            scale = max(1, 300 // self.res)
            self.raster_y += iv * scale
            self.y = self.raster_y
            self.seed = b''
        elif key == '*ca':
            self.rect_w = iv
        elif key == '*cb':
            self.rect_h = iv
        elif key == '*ch':
            self.rect_w = int(float(v) * 300 / 720)
        elif key == '*cv':
            self.rect_h = int(float(v) * 300 / 720)
        elif key == '*cg':
            self.pattern_id = iv
        elif key == '*cp':
            if iv in (0, 2, 3) and not (iv == 2 and self.pattern_id == 0) and iv != 1:
                pat = None
                if iv == 2 and self.pattern_id < 100:
                    g = max(1, min(100, self.pattern_id))
                    step = max(1, round((100 / g) ** 0.5))
                    pat = lambda x, y, s=step: x % s == 0 and y % s == 0
                if iv != 1:
                    self.cur().fill(self.x, self.y, self.rect_w, self.rect_h, pat)
        elif key == '*cd':
            self.font_id = iv
        elif key == '*ce':
            self.char_code = iv
        elif key == '(x':
            self.primary = iv
        elif key == ')x':
            self.secondary = iv
        elif key == '&lx':
            pass

    def run(self, d):
        i, n = 0, len(d)
        while i < n:
            c = d[i]
            if c == 0x1b and i + 1 < n:
                c1 = d[i + 1]
                if c1 == ord('E'):
                    self.eject(); i += 2
                    self.x = 0; self.y = self.top_margin; self.compress = 0; self.res = 75
                    continue
                if 0x21 <= c1 <= 0x2f:          # parameterised command
                    pc = chr(c1); j = i + 2
                    gc = ''
                    if j < n and 0x60 <= d[j] <= 0x7e:
                        gc = chr(d[j]); j += 1
                    while j < n:
                        m = re.match(rb'[+-]?[0-9]*(?:\.[0-9]*)?', d[j:j + 32])
                        val = m.group(0).decode()
                        j += len(m.group(0))
                        if j >= n:
                            break
                        t = chr(d[j]); j += 1
                        data = b''
                        if t in 'Ww' or (pc + gc + t.upper()) == '*bV':
                            cnt = int(float(val)) if val not in ('', '+', '-', '.') else 0
                            data = d[j:j + cnt]; j += cnt
                        cmd = pc + gc + t.upper()
                        if cmd == '(sW':
                            self.char_download(data)
                        elif cmd == ')sW':
                            self.font_header(data)
                        else:
                            self.param(pc, gc, val, t, data)
                        if not ('a' <= t <= 'z'):
                            break
                    i = j
                    continue
                i += 2
                continue
            if c == 0x0c:
                self.eject(force=True); i += 1; continue
            if c == 0x0d:
                self.x = 0; i += 1; continue
            if c == 0x0a:
                self.y += self.vmi; i += 1; continue
            if c == 0x08:
                self.x = max(0, self.x - self.hmi); i += 1; continue
            if c == 0x09:
                tab = self.hmi * 8
                self.x = (self.x // tab + 1) * tab; i += 1; continue
            if c == 0x0e:
                self.shift = True; i += 1; continue
            if c == 0x0f:
                self.shift = False; i += 1; continue
            if c >= 0x20:
                self.text(c)
            i += 1
        self.eject()


def write_pdf(pages, out, force_paper=None):
    objs = []
    def add(b):
        objs.append(b); return len(objs)
    kids = []
    pages_obj = None
    page_ids = []
    for pg, paper, orient in pages:
        w, h = pg.w, pg.h
        data = zlib.compress(bytes(b ^ 0xff for b in pg.bits), 6)   # PDF: 1 = white for DeviceGray
        img = add(b'<< /Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceGray '
                  b'/BitsPerComponent 1 /Filter /FlateDecode /Length %d >>\nstream\n' % (w, h, len(data)) + data + b'\nendstream')
        pw, ph = w * 72.0 / 300, h * 72.0 / 300
        if force_paper:
            fw, fh, _ = PAPER[BYNAME[force_paper]]
            if orient & 1:
                fw, fh = fh, fw
            pw, ph = fw * 72.0 / 300, fh * 72.0 / 300
        content = b'q %.2f 0 0 %.2f 0 0 cm /Im0 Do Q' % (pw, ph)
        cs = add(b'<< /Length %d >>\nstream\n' % len(content) + content + b'\nendstream')
        page_ids.append((img, cs, pw, ph))
    pages_obj = len(objs) + len(page_ids) + 1
    for img, cs, pw, ph in page_ids:
        kids.append(add(b'<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %.2f %.2f] /Resources << /XObject << /Im0 %d 0 R >> >> '
                        b'/Contents %d 0 R >>' % (pages_obj, pw, ph, img, cs)))
    add(b'<< /Type /Pages /Kids [%s] /Count %d >>' % (b' '.join(b'%d 0 R' % k for k in kids), len(kids)))
    cat = add(b'<< /Type /Catalog /Pages %d 0 R >>' % pages_obj)
    o = bytearray(b'%PDF-1.4\n%\xe2\xe3\xcf\xd3\n')
    offs = []
    for k, b in enumerate(objs, 1):
        offs.append(len(o))
        o += b'%d 0 obj\n' % k + b + b'\nendobj\n'
    x = len(o)
    o += b'xref\n0 %d\n0000000000 65535 f \n' % (len(objs) + 1)
    for off in offs:
        o += b'%010d 00000 n \n' % off
    o += b'trailer\n<< /Size %d /Root %d 0 R >>\nstartxref\n%d\n%%%%EOF\n' % (len(objs) + 1, cat, x)
    with open(out, 'wb') as f:
        f.write(o)


def main():
    args = sys.argv[1:]
    paper = None
    if '--paper' in args:
        k = args.index('--paper'); paper = args[k + 1]; del args[k:k + 2]
    if len(args) != 2:
        sys.exit(__doc__)
    data = open(args[0], 'rb').read()
    p = PCL(BYNAME.get(paper, 2) if paper else 2)
    p.run(data)
    if not p.pages:
        p.pages.append((Page(*p.dims()), p.paper, p.orient))
    write_pdf(p.pages, args[1], paper)
    print(f'{args[1]}: {len(p.pages)} page(s), paper {PAPER.get(p.pages[0][1], PAPER[2])[2]}')


if __name__ == '__main__':
    main()
