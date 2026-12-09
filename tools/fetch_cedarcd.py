#!/usr/bin/env python3
"""fetch_cedarcd.py OUTDIR [ROOT]: fetch the CSL-93-16 Cedar CD-ROM tree.

The Computer History Museum archive exposes the CD as nested `.index.html`
pages rather than a tarball.  This crawler follows those pages, downloads only
the `(Original)` file payloads, preserving the capitalization shown by the
archive.  Cedar's original hsfs mount accepted those names case-insensitively;
the launcher emulates that with GVX_CASEFOLD.

Files are downloaded to temporary names and moved into place, so rerunning the
command resumes a partial tree.  One archive entry (`Cedar/release/commands/
TorchTaken`) is currently missing on the server and is reported as an error.
"""
import html.parser
import os
import sys
import urllib.parse
import urllib.request

ROOT = 'https://xeroxparcarchive.computerhistory.org/_cdcsl_93-16_/1/.index.html'


class Index(html.parser.HTMLParser):
    def __init__(self):
        super().__init__()
        self.links = []
    def handle_starttag(self, tag, attrs):
        if tag == 'a':
            self.href = dict(attrs).get('href', '')
    def handle_data(self, data):
        if getattr(self, 'href', None):
            self.links.append((self.href, data.strip()))
            self.href = ''


def fetch(url, binary=False):
    req = urllib.request.Request(url, headers={'User-Agent': 'gvx-port cedarcd fetcher'})
    with urllib.request.urlopen(req, timeout=30) as r:
        d = r.read()
    return d if binary else d.decode('utf-8', 'replace')


def crawl(base, out, limit=0):
    todo = [(base, '')]
    files = []
    errors = []
    seen = set()
    while todo:
        url, rel = todo.pop()
        if url in seen:
            continue
        seen.add(url)
        try:
            page = fetch(url)
        except Exception as e:
            errors.append((url, e))
            continue
        p = Index()
        p.feed(page)
        for href, text in p.links:
            href = urllib.parse.unquote(href)
            if href.startswith('.') or href.startswith('/'):
                continue
            if href.endswith('/.index.html'):
                name = text.rstrip('>').strip() or href.split('/')[-2]
                todo.append((urllib.parse.urljoin(url, href), os.path.join(rel, name)))
            elif text == '(Original)':
                name = os.path.basename(href)
                if name:
                    files.append((urllib.parse.urljoin(url, href), os.path.join(rel, name)))
    print(f'{len(files)} files')
    done = err = skipped = 0
    for i, (url, rel) in enumerate(sorted(files, key=lambda x: x[1])):
        if limit and done >= limit:
            break
        dst = os.path.join(out, rel)
        if os.path.exists(dst) and not os.path.islink(dst) and os.path.getsize(dst) > 0:
            skipped += 1
            continue
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        tmp = dst + '.part'
        try:
            d = fetch(url, True)
            with open(tmp, 'wb') as f:
                f.write(d)
            if d.startswith((b'#!', b'\x7fELF')) or rel.endswith(('/xrpcr', '/pcr_execserver')):
                os.chmod(tmp, 0o755)
            os.replace(tmp, dst)
            done += 1
        except Exception as e:
            try:
                os.unlink(tmp)
            except OSError:
                pass
            errors.append((url, e))
            err += 1
        if (done + err) % 500 == 0:
            print(f'{done + err}/{len(files)} files', flush=True)
    print(f'{done} downloaded, {skipped} already present, {err} errors')
    for url, e in errors[:20]:
        print(f'error: {e} {url}', file=sys.stderr)
    return 1 if err else 0


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        print(__doc__)
        sys.exit(2)
    out = sys.argv[1]
    root = sys.argv[2] if len(sys.argv) == 3 else ROOT
    os.makedirs(out, exist_ok=True)
    sys.exit(crawl(root, out, int(os.environ.get('CEDARCD_LIMIT', '0'))))
