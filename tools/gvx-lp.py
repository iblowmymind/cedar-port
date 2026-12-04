#!/usr/bin/env python3
"""
gvx-lp.py - /usr/bin/lp for GlobalView's UNIX Printing (installed in the GVX root, where
the runtime resolves the Solaris path /usr/bin/lp).

GlobalView's UNIX Printing finds printers in /etc/lp/printers/<name>/ (the GVX root's, kept
in step with the host's printers by tools/activate.sh and the gvx wrapper), converts the
document to PostScript in /tmp and runs `/usr/bin/lp -c -d <name> <file>`.

The PostScript names Xerox fonts (XeroxClassic-000, XeroxModern-Bold-041, ...) that no
host PostScript interpreter has; a printer without them substitutes Courier, and text
loses its metrics.  This shim embeds every Xerox Type 1 font the job uses, from the
PostScriptPrinterFonts directory of the GlobalView 2.1 CD (installed in
/opt/XSoft/GVX/psfonts), as %%BeginResource sections before the job's own code, then

  - destination GlobalView_PDF (or any destination when the host has no lp): converts the
    job to PDF (Ghostscript; macOS pstopdf/cupsfilter) and hands it to the host print
    dialog / Desktop exactly as the virtual LaserJet does (tools/gvx-printd.py);
  - any other destination: passes the job to the host's lp (CUPS) for that printer.

It answers like Solaris lp ("request id is <dest>-<n> (1 file(s))").  Each job is logged
to /tmp/.gvx-lp.<uid>.log; GVX_LP_KEEP=DIR keeps a copy of the PostScript after embedding.
"""
import glob, importlib.util, os, re, shutil, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.realpath(__file__))
FONT_DIRS = [os.environ.get('GVX_PSFONTS', ''), os.path.join(HERE, '..', 'psfonts'), '/opt/XSoft/GVX/psfonts']
PDF_DEST = 'GlobalView_PDF'
DROP = os.environ.get('GVX_PRINT_DROP', '/tmp/.gvx-printer/jobs')
HOST_LP = [p for p in ('/usr/bin/lp', '/usr/local/bin/lp', '/opt/homebrew/bin/lp')
           if os.path.exists(p) and os.path.realpath(p) != os.path.realpath(__file__)]
LOG = f'/tmp/.gvx-lp.{os.getuid()}.log'


def log(msg):
    with open(LOG, 'a') as f:
        f.write(time.strftime('%Y-%m-%d %H:%M:%S ') + msg + '\n')


# Type 1 fonts ---------------------------------------------------------------------------
def font_index():
    idx = {}
    for d in FONT_DIRS:
        for p in sorted(glob.glob(os.path.join(d, '*.pf[ab]'))) if d else []:
            with open(p, 'rb') as f:
                head = f.read(4000)
            m = re.search(rb'/FontName\s*/(\S+)', head)
            if m:
                idx.setdefault(m.group(1).decode('latin1'), p)
    return idx


def pfa(path):
    """The font as PostScript text: PFB segments decoded, the eexec part in hex."""
    data = open(path, 'rb').read()
    # the CD's .pfb files carry a font-vendor header before the PFB segments
    i = data.find(b'\x80\x01')
    while i >= 0 and data[i + 6:i + 8] != b'%!':
        i = data.find(b'\x80\x01', i + 1)
    if i < 0:
        j = data.find(b'%!')
        return data[j:] if j >= 0 else data
    out = bytearray()
    while i + 1 < len(data) and data[i] == 0x80:
        t = data[i + 1]
        if t == 3:
            break
        n = int.from_bytes(data[i + 2:i + 6], 'little')
        seg = data[i + 6:i + 6 + n]
        i += 6 + n
        if t == 1:
            out += seg.replace(b'\r\n', b'\n').replace(b'\r', b'\n')
        else:
            h = seg.hex().encode()
            out += b'\n'.join(h[k:k + 64] for k in range(0, len(h), 64)) + b'\n'
    return bytes(out)


FONT_USE = re.compile(rb'/([A-Za-z][\w.+-]*)\s*(?:findfont|ff\b|selectfont)|'
                      rb'%%(?:DocumentNeededResources|DocumentFonts|DocumentNeededFonts|IncludeFont|IncludeResource|\+)'
                      rb':?\s*(?:font\s+)?([^\r\n]*)')


def embed_fonts(ps, idx):
    wanted = []
    for m in FONT_USE.finditer(ps):
        names = [m.group(1)] if m.group(1) else (m.group(2) or b'').split()
        for n in names:
            n = n.decode('latin1')
            if n in idx and n not in wanted:
                wanted.append(n)
    wanted = [n for n in wanted if not re.search(rb'/FontName\s*/' + re.escape(n.encode()) + rb'\b', ps)]
    if not wanted:
        return ps, []
    res = b''.join(b'%%BeginResource: font ' + n.encode() + b'\n' + pfa(idx[n]).rstrip(b'\n') +
                   b'\n%%EndResource\n' for n in wanted)
    # after the header comments (fonts must exist before the prolog or setup uses them)
    m = re.search(rb'^%%EndComments[^\n]*\n', ps, re.M)
    if m:
        at = m.end()
    elif ps.startswith(b'%!'):
        at = ps.find(b'\n') + 1
    else:
        at = 0
    return ps[:at] + res + ps[at:], wanted


# destinations ---------------------------------------------------------------------------
def to_pdf(ps_path, pdf_path):
    if shutil.which('gs'):
        # GlobalView's "Default" paper size leaves the page size to the printer: US Letter,
        # as on the Xerox/Sun printers it shipped for, unless GVX_PAPER says otherwise (a4, ...)
        cmd = ['gs', '-q', '-dSAFER', '-dNOPAUSE', '-dBATCH', '-sDEVICE=pdfwrite', '-dAutoRotatePages=/None',
               '-sPAPERSIZE=' + os.environ.get('GVX_PAPER', 'letter'), f'-sOutputFile={pdf_path}', ps_path]
    elif shutil.which('ps2pdf'):
        cmd = ['ps2pdf', ps_path, pdf_path]
    elif os.path.exists('/usr/bin/pstopdf'):                 # macOS up to 13
        cmd = ['/usr/bin/pstopdf', ps_path, '-o', pdf_path]
    elif shutil.which('cupsfilter'):
        with open(pdf_path, 'wb') as out:
            r = subprocess.run(['cupsfilter', '-m', 'application/pdf', ps_path], stdout=out,
                               stderr=subprocess.PIPE)
        return r.returncode == 0 and os.path.getsize(pdf_path) > 0
    else:
        return False
    r = subprocess.run(cmd, capture_output=True)
    if r.returncode:
        log('PDF conversion failed: ' + r.stderr.decode(errors='replace').strip())
    return r.returncode == 0 and os.path.exists(pdf_path) and os.path.getsize(pdf_path) > 0


def present(pdf):
    spec = importlib.util.spec_from_file_location('gvx_printd', os.path.join(HERE, 'gvx-printd.py'))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    if not os.environ.get('DISPLAY') and os.environ.get('GVX_HOST_DISPLAY'):
        os.environ['DISPLAY'] = os.environ['GVX_HOST_DISPLAY']
    m.present(pdf)


def main():
    args = sys.argv[1:]
    dest, copies, title, opts, files = os.environ.get('LPDEST') or PDF_DEST, 1, None, [], []
    while args:
        a = args.pop(0)
        if a in ('-c', '-s', '-m', '-w', '-r', '-R'):
            continue
        if a.startswith('-') and len(a) >= 2 and a[1] in 'dntoqPTyHfS':
            v = a[2:] or (args.pop(0) if args else '')
            if a[1] == 'd':
                dest = v
            elif a[1] == 'n':
                copies = max(1, int(v or 1))
            elif a[1] == 't':
                title = v
            elif a[1] == 'o':
                opts.append(v)
            continue
        files.append(a)
    data = b''.join(open(f, 'rb').read() for f in files) if files else sys.stdin.buffer.read()
    # GlobalView frames its PostScript with ^D (end of job on serial PostScript printers)
    data = data.strip(b'\x04\r\n')
    is_ps = data.lstrip(b'\x04 \t\r\n')[:2] == b'%!'
    used = []
    if is_ps:
        data = data.replace(b'\r\n', b'\n')
        data, used = embed_fonts(data, font_index())
    fd, ps = tempfile.mkstemp(prefix='gvx-lp-', suffix='.ps' if is_ps else '.txt')
    with os.fdopen(fd, 'wb') as f:
        f.write(data)
    if os.environ.get('GVX_LP_KEEP'):
        shutil.copy(ps, os.environ['GVX_LP_KEEP'])
    n = int(time.time()) % 100000
    log(f'job {dest}-{n}: {len(data)} bytes {"PostScript" if is_ps else "text"}, copies {copies}, '
        f'fonts embedded: {", ".join(used) or "none"}')
    if dest == PDF_DEST or not HOST_LP:
        pdf = ps[:ps.rfind('.')] + '.pdf'
        if is_ps and to_pdf(ps, pdf):
            os.unlink(ps)
            out = pdf
        else:
            out = ps
            log('no PostScript to PDF converter (install Ghostscript): handing on ' + ('PostScript' if is_ps else 'text'))
        # GlobalView runs lp as its own user (xwssysu): the desktop user's print daemon
        # (tools/gvx-printd.py) picks the file up from its drop directory and presents it
        if os.path.isdir(DROP) and os.access(DROP, os.W_OK):
            dst = os.path.join(DROP, f'{dest}-{n}-{os.getpid()}' + os.path.splitext(out)[1])
            shutil.move(out, dst + '.part')
            os.chmod(dst + '.part', 0o666)
            os.rename(dst + '.part', dst)
            log(f'handed {dst} to gvx-printd')
        elif os.fork() == 0:            # no daemon: present it ourselves, in the background
            os.setsid()
            try:
                present(out)
            finally:
                os._exit(0)
    else:
        cmd = [HOST_LP[0], '-d', dest, '-n', str(copies)] + (['-t', title] if title else [])
        for o in opts:
            cmd += ['-o', o]
        r = subprocess.run(cmd + [ps], capture_output=True, text=True)
        os.unlink(ps)
        log(f'{" ".join(cmd)}: {r.returncode} {r.stdout.strip()} {r.stderr.strip()}')
        if r.returncode:
            sys.stderr.write(r.stderr)
            return 1
    print(f'request id is {dest}-{n} (1 file(s))')
    return 0


if __name__ == '__main__':
    sys.exit(main())
