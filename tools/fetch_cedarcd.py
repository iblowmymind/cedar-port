#!/usr/bin/env python3
"""fetch_cedarcd.py OUTDIR [ISO]: fetch the CSL-93-16 Cedar CD-ROM tree.

The Computer History Museum publishes the authoritative CD image as
DISC_IMAGE_NUMBER_1.iso.  This downloader verifies that image and extracts it
with the small ISO9660/Rock Ridge reader in iso9660.py, preserving the disc's
capitalization, permissions, dotfiles, YMTRANS.TBL files, and symlinks.  The
nested `.index.html` archive is not used: it omits those symlinks and several
hundred metadata files.

ISO may be a local path or URL.  Downloaded images are cached as OUTDIR.iso.
"""
import hashlib
import os
import sys
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import iso9660

ISO_URL = 'https://softwarepreservation.computerhistory.org/mesa/src/cedar/DISC_IMAGE_NUMBER_1.iso'
ISO_SHA256 = '37fb2dbfc902a1364208a2b592e7a6c5ff8820ab3c7384db28af84e6b6ef5a69'


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


def download(url, dst):
    tmp = dst + '.part'
    req = urllib.request.Request(url, headers={'User-Agent': 'gvx-port cedarcd fetcher'})
    with urllib.request.urlopen(req, timeout=60) as r, open(tmp, 'wb') as f:
        total = int(r.headers.get('Content-Length') or 0)
        done = 0
        while True:
            b = r.read(1 << 20)
            if not b:
                break
            f.write(b)
            done += len(b)
            if total and done == total:
                print(f'{done // (1 << 20)} MiB downloaded', flush=True)
    os.replace(tmp, dst)


def main(out, source):
    if source.startswith(('http://', 'https://')):
        iso_path = out.rstrip(os.sep) + '.iso'
        if not os.path.exists(iso_path) or sha256(iso_path) != ISO_SHA256:
            os.makedirs(os.path.dirname(os.path.abspath(iso_path)), exist_ok=True)
            print(f'downloading {source}', flush=True)
            download(source, iso_path)
    else:
        iso_path = source
    got = sha256(iso_path)
    if got != ISO_SHA256:
        raise RuntimeError(f'{iso_path}: sha256 {got}, expected {ISO_SHA256}')
    n = iso9660.extract(iso_path, out)
    print(f'{n} CD entries extracted to {out}')
    return 0


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        print(__doc__)
        sys.exit(2)
    try:
        sys.exit(main(sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else ISO_URL))
    except Exception as e:
        print(f'fetch_cedarcd: {e}', file=sys.stderr)
        sys.exit(1)
