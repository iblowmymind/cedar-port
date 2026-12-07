#!/usr/bin/env python3
"""
gvx-printd.py [--dev PATH] [--outdir DIR] [--once FILE] - the virtual LaserJet behind
GlobalView's Local Printing.

GlobalView's HP LaserJet III print manager writes PCL to /dev/bpp0, the Sun parallel
port; the runtime opens PATH (a FIFO, default /tmp/.gvx-printer/bpp0, or $GVX_PRINTER_DEV)
instead and answers the port's ioctls as a ready printer.  UNIX Printing jobs to the
GlobalView_PDF destination arrive as PDFs in jobs/ beside the FIFO (tools/gvx-lp.py runs as
GlobalView's user and leaves them there) and are presented the same way.  Jobs printed while no daemon
was listening were spooled to spool-*.pcl next to the FIFO; they are rendered at start.  This daemon reads the FIFO, cuts the
stream into jobs (a job ends when the printer is closed, or after 4 s without data),
renders each job with pcl2pdf.py at the paper size the job selected (the Local Printer's
paper size setting in GlobalView), and hands the PDF to the host:

  macOS   the PDF is first saved on the active Desktop, then the standard print
          dialog is shown for it (PDFKit through osascript/JavaScript for
          Automation).  The Desktop copy stays in place whether printing succeeds,
          is cancelled, or the dialog cannot be shown.
  Linux   the PDF is first saved to the XDG Desktop directory, then a GTK print
          dialog is shown when python3-gi with Gtk 3 and Poppler is available;
          the Desktop copy stays in place either way and is announced with
          notify-send.

GVX_PRINT_ACTION=save|dialog|none overrides the choice (save skips the dialog, none only
renders); GVX_PRINT_DIR sets where PDFs are saved.  --once FILE renders and presents one
PCL file and exits (for testing).
"""
import os, select, shutil, subprocess, sys, tempfile, threading, time

HERE = os.path.dirname(os.path.abspath(__file__))
PCL2PDF = os.path.join(HERE, 'pcl2pdf.py')


def log(msg):
    sys.stderr.write(time.strftime('%H:%M:%S ') + 'gvx-printd: ' + msg + '\n')
    sys.stderr.flush()


def output_dir(path):
    try:
        os.makedirs(path, exist_ok=True)
    except OSError:
        return None
    return path if os.path.isdir(path) else None


def mac_desktop():
    queries = [
        ['osascript', '-e', 'POSIX path of (path to desktop folder)'],
        ['osascript', '-l', 'JavaScript', '-e',
         'ObjC.import("Foundation"); var urls = $.NSFileManager.defaultManager.'
         'URLsForDirectoryInDomains($.NSDesktopDirectory, $.NSUserDomainMask);'
         'ObjC.unwrap(urls.objectAtIndex(0).path)'],
    ]
    for cmd in queries:
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.SubprocessError):
            continue
        path = r.stdout.strip()
        if r.returncode == 0 and path.startswith('/'):
            return path
    return None


def xdg_desktop():
    home = os.path.expanduser('~')
    if shutil.which('xdg-user-dir'):
        try:
            r = subprocess.run(['xdg-user-dir', 'DESKTOP'], capture_output=True, text=True, timeout=10)
            path = r.stdout.strip()
            if r.returncode == 0 and path.startswith('/') and os.path.abspath(path) != os.path.abspath(home):
                return path
        except (OSError, subprocess.SubprocessError):
            pass
    config = os.path.join(os.environ.get('XDG_CONFIG_HOME', os.path.join(home, '.config')), 'user-dirs.dirs')
    try:
        for line in open(config):
            if line.startswith('XDG_DESKTOP_DIR='):
                path = line.split('=', 1)[1].strip().strip('"')
                path = path.replace('${HOME}', home).replace('$HOME', home)
                if path.startswith('/'):
                    return path
    except OSError:
        pass
    return None


def desktop():
    d = os.environ.get('GVX_PRINT_DIR')
    if d:
        return output_dir(d) or tempfile.gettempdir()
    candidates = []
    if sys.platform == 'darwin':
        candidates.append(mac_desktop())
    elif os.name == 'posix':
        candidates.append(xdg_desktop())
    candidates.append(os.path.expanduser('~/Desktop'))
    for c in candidates:
        if c:
            d = output_dir(c)
            if d:
                return d
    for c in (os.path.expanduser('~'), tempfile.gettempdir()):
        if os.path.isdir(c):
            return c
    return tempfile.gettempdir()


def keep(pdf):
    base = os.path.join(desktop(), 'GlobalView ' + time.strftime('%Y-%m-%d %H.%M.%S'))
    dest, n = base + '.pdf', 1
    while os.path.exists(dest):     # (two jobs kept in the same second)
        n += 1
        dest = f'{base} ({n}).pdf'
    shutil.move(pdf, dest)
    log(f'saved {dest}')
    if sys.platform != 'darwin' and shutil.which('notify-send'):
        subprocess.run(['notify-send', 'GlobalView printed', dest], check=False)
    return dest


MAC_DIALOG = r'''
ObjC.import('PDFKit'); ObjC.import('AppKit');
function run(argv) {
  var app = $.NSApplication.sharedApplication;
  app.setActivationPolicy($.NSApplicationActivationPolicyAccessory);
  app.activateIgnoringOtherApps(true);
  var doc = $.PDFDocument.alloc.initWithURL($.NSURL.fileURLWithPath(argv[0]));
  var info = $.NSPrintInfo.sharedPrintInfo;
  var op = doc.printOperationForPrintInfoScalingModeAutoRotate(info, $.kPDFPrintPageScaleNone, true);
  op.jobTitle = 'GlobalView';
  op.showsPrintPanel = true;
  op.showsProgressPanel = true;
  return op.runOperation ? 'printed' : 'cancelled';
}
'''

GTK_DIALOG = r'''
import sys, gi
from urllib.parse import quote
gi.require_version('Gtk', '3.0'); gi.require_version('Poppler', '0.18')
from gi.repository import Gtk, Poppler
doc = Poppler.Document.new_from_file('file://' + quote(sys.argv[1]), None)
op = Gtk.PrintOperation()
op.set_job_name('GlobalView')
op.set_n_pages(doc.get_n_pages())
op.set_use_full_page(True)
op.set_unit(Gtk.Unit.POINTS)
def draw(op, ctx, n):
    page = doc.get_page(n)
    w, h = page.get_size()
    cr = ctx.get_cairo_context()
    sx, sy = ctx.get_width() / w, ctx.get_height() / h
    s = min(sx, sy)
    cr.scale(s, s)
    page.render_for_printing(cr)
op.connect('draw-page', draw)
res = op.run(Gtk.PrintOperationAction.PRINT_DIALOG, None)
print('printed' if res == Gtk.PrintOperationResult.APPLY else 'cancelled')
'''


def gtk_available():
    try:
        r = subprocess.run([sys.executable, '-c', "import gi; gi.require_version('Gtk','3.0'); gi.require_version('Poppler','0.18'); "
                            "from gi.repository import Gtk, Poppler"], capture_output=True, timeout=20)
        return r.returncode == 0 and bool(os.environ.get('DISPLAY') or os.environ.get('WAYLAND_DISPLAY'))
    except Exception:
        return False


def present(pdf):
    action = os.environ.get('GVX_PRINT_ACTION', 'dialog')
    if action == 'none':
        log(f'rendered {pdf}')
        return
    pdf = keep(pdf)
    if action == 'save':
        return
    if sys.platform == 'darwin':
        r = subprocess.run(['osascript', '-l', 'JavaScript', '-e', MAC_DIALOG, pdf], capture_output=True, text=True)
        if r.stdout.strip() == 'printed':
            log('printed through the macOS print dialog; Desktop copy kept')
        else:
            log('macOS print dialog did not print; Desktop copy kept')
        return
    if gtk_available():
        r = subprocess.run([sys.executable, '-c', GTK_DIALOG, pdf], capture_output=True, text=True)
        if r.stdout.strip() == 'printed':
            log('printed through the GTK print dialog; Desktop copy kept')
        else:
            log('GTK print dialog did not print; Desktop copy kept')
        return


def render(pcl_path):
    fd, pdf = tempfile.mkstemp(prefix='gvx-print-', suffix='.pdf')
    os.close(fd)
    r = subprocess.run([sys.executable, PCL2PDF, pcl_path, pdf], capture_output=True, text=True)
    if r.returncode:
        log('pcl2pdf failed: ' + r.stderr.strip())
        os.unlink(pdf)
        return None
    log(r.stdout.strip())
    return pdf


def job_done(data, keep_pcl):
    if not data.strip(b'\x1bE\r\n\x0c '):
        return
    fd, pcl = tempfile.mkstemp(prefix='gvx-print-', suffix='.pcl')
    with os.fdopen(fd, 'wb') as f:
        f.write(data)
    if keep_pcl:
        shutil.copy(pcl, os.path.join(keep_pcl, os.path.basename(pcl)))
    pdf = render(pcl)
    os.unlink(pcl)
    if pdf:
        # present in the background so the next job is not held up by an open dialog
        threading.Thread(target=present, args=(pdf,), daemon=True).start()


def watch_drop(drop):
    """UNIX Printing jobs: tools/gvx-lp.py (run by GlobalView as its own user) leaves the
    finished PDF here for the desktop user's daemon to present."""
    while True:
        try:
            names = sorted(os.listdir(drop))
        except OSError:
            names = []
        for f in names:
            if f.endswith('.part') or f.startswith('.'):
                continue
            p = os.path.join(drop, f)
            fd, own = tempfile.mkstemp(prefix='gvx-print-', suffix=os.path.splitext(f)[1])
            os.close(fd)
            try:
                shutil.copyfile(p, own)
                os.unlink(p)
            except OSError as e:
                log(f'cannot take {p}: {e}')
                os.unlink(own)
                continue
            log(f'UNIX Printing job {f}')
            threading.Thread(target=present, args=(own,), daemon=True).start()
        time.sleep(2)


def watch_session():
    """Exit once GlobalView has quit: no GVXPackage of this install has run for two checks
    in a row (a minute apart), after one was seen or ten minutes went by."""
    gvx = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'system', 'bin', 'GVXPackage')
    seen, missing, waited = False, 0, 0
    while True:
        time.sleep(60)
        waited += 60
        try:
            out = subprocess.run(['ps', '-A', '-o', 'command='], capture_output=True, text=True).stdout
        except OSError:
            continue
        running = any(gvx in l.replace('//', '/') for l in out.splitlines())
        seen = seen or running
        missing = 0 if running else missing + 1
        if missing >= 2 and (seen or waited >= 600):
            log('GlobalView is not running: exiting')
            pidf = '/tmp/.gvx-printd.%d.pid' % os.getuid()
            try:
                if open(pidf).read().strip() == str(os.getpid()):
                    os.unlink(pidf)
            except OSError:
                pass
            os._exit(0)


def main():
    args = sys.argv[1:]
    dev = os.environ.get('GVX_PRINTER_DEV') or '/tmp/.gvx-printer/bpp0'
    keep_pcl = os.environ.get('GVX_PRINT_KEEP_PCL')
    while args:
        a = args.pop(0)
        if a == '--dev':
            dev = args.pop(0)
        elif a == '--outdir':
            os.environ['GVX_PRINT_DIR'] = args.pop(0)
        elif a == '--once':
            pdf = render(args.pop(0))
            if pdf:
                present(pdf)
            return
        else:
            sys.exit(__doc__)
    d = os.path.dirname(dev)
    os.makedirs(d, exist_ok=True)
    try:
        os.chmod(d, 0o1777)
    except OSError:
        pass
    if not os.path.exists(dev):
        os.mkfifo(dev)
    try:
        os.chmod(dev, 0o666)   # the print manager runs as GlobalView's user (xwssysu)
    except OSError:
        pass
    drop = os.path.join(d, 'jobs')
    os.makedirs(drop, exist_ok=True)
    try:
        os.chmod(drop, 0o777)            # gvx-lp.py writes here as GlobalView's user
    except OSError:
        pass
    threading.Thread(target=watch_drop, args=(drop,), daemon=True).start()
    threading.Thread(target=watch_session, daemon=True).start()
    log(f'virtual LaserJet on {dev}')
    for f in sorted(os.listdir(d)):
        if f.startswith('spool-') and f.endswith('.pcl'):
            p = os.path.join(d, f)
            job_done(open(p, 'rb').read(), keep_pcl)
            os.unlink(p)
    while True:
        fd = os.open(dev, os.O_RDONLY)          # blocks until GlobalView opens the port
        data = bytearray()
        while True:
            r, _, _ = select.select([fd], [], [], 4.0)
            if not r:
                if data:
                    job_done(bytes(data), keep_pcl); data = bytearray()
                continue
            chunk = os.read(fd, 65536)
            if not chunk:                        # the print manager closed the port
                break
            data += chunk
        os.close(fd)
        job_done(bytes(data), keep_pcl)


if __name__ == '__main__':
    main()
