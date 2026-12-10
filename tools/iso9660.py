"""Small ISO9660/Rock Ridge reader used to extract the Cedar CD image.

It implements the pieces needed by the CSL-93-16 disc: primary-volume directory
records, Rock Ridge names, POSIX permissions, symlinks, and recording times.
It deliberately does not implement multi-extent files, hard-link aliasing, or
zisofs compression.
"""
import calendar
import mmap
import os
import stat

SECTOR = 2048


def _both32(d, off):
    return int.from_bytes(d[off:off + 4], 'little')


def _decode_time(d):
    if len(d) < 7 or not d[0]:
        return None
    try:
        tz = int.from_bytes(d[6:7], 'big', signed=True) * 15 * 60
        return calendar.timegm((d[0] + 1900, d[1], d[2], d[3], d[4], d[5], 0, 0, 0)) - tz
    except (ValueError, OverflowError):
        return None


class Entry:
    def __init__(self, path, extent, size, is_dir, mode, target, mtime):
        self.path = path
        self.extent = extent
        self.size = size
        self.is_dir = is_dir
        self.mode = mode
        self.target = target
        self.mtime = mtime

    @property
    def is_symlink(self):
        return self.target is not None


class ISO:
    def __init__(self, path):
        self.path = path
        self.f = open(path, 'rb')
        self.d = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)
        pvd = self.d[16 * SECTOR:17 * SECTOR]
        if pvd[:7] != b'\x01CD001\x01':
            raise ValueError('no ISO9660 primary volume descriptor')
        self.root = self._record(pvd[156:190], '')

    def _record(self, r, parent):
        ln = r[0]
        if ln < 34:
            raise ValueError('short ISO directory record')
        extent = _both32(r, 2)
        size = _both32(r, 10)
        mtime = _decode_time(r[18:25])
        is_dir = bool(r[25] & 2)
        nl = r[32]
        rawname = r[33:33 + nl]
        su_start = 33 + nl + (1 if nl % 2 == 0 else 0)
        su = r[su_start:ln]

        name = None
        names = []
        mode = None
        sl = []
        i = 0
        while i + 4 <= len(su):
            sig = su[i:i + 2]
            elen = su[i + 2]
            if elen < 4 or i + elen > len(su):
                break
            e = su[i:i + elen]
            if sig == b'NM':
                names.append(e[5:])
            elif sig == b'PX' and len(e) >= 8:
                mode = int.from_bytes(e[4:8], 'little')
            elif sig == b'SL':
                sl.append(e[5:])
            i += elen
        if names:
            name = b''.join(names).decode('utf-8', 'surrogateescape')
        elif rawname == b'\0':
            name = ''
        elif rawname == b'\1':
            name = '..'
        else:
            name = rawname.decode('utf-8', 'surrogateescape').split(';', 1)[0]

        target = self._symlink_target(sl)
        if target is not None:
            mode = stat.S_IFLNK | 0o777
        elif mode is None:
            mode = (stat.S_IFDIR if is_dir else stat.S_IFREG) | (0o755 if is_dir else 0o644)
        path = os.path.join(parent, name) if parent else name
        return Entry(path, extent, size, is_dir, mode, target, mtime)

    @staticmethod
    def _symlink_target(chunks):
        if not chunks:
            return None
        data = b''.join(chunks)
        vals = []
        continued = ''
        i = 0
        while i + 2 <= len(data):
            flags, ln = data[i], data[i + 1]
            i += 2
            raw = data[i:i + ln]
            i += ln
            if flags & 2:
                val = '.'
            elif flags & 4:
                val = '..'
            elif flags & 8:
                val = ''
            elif flags & 16 or flags & 32:
                val = ''
            else:
                val = raw.decode('utf-8', 'surrogateescape')
            val = continued + val
            if flags & 1:
                continued = val
                continue
            continued = ''
            vals.append(val)
        if continued:
            vals.append(continued)
        if not vals:
            return ''
        root = vals[0] == ''
        out = '/'.join(v for v in vals if v != '')
        return ('/' if root else '') + out

    def _dir_bytes(self, entry):
        return self.d[entry.extent * SECTOR:entry.extent * SECTOR + entry.size]

    def children(self, entry):
        data = self._dir_bytes(entry)
        pos = 0
        out = []
        while pos < len(data):
            ln = data[pos] if pos < len(data) else 0
            if not ln:
                pos = (pos + SECTOR - 1) // SECTOR * SECTOR
                continue
            rec = data[pos:pos + ln]
            child = self._record(rec, entry.path)
            if child.path.split(os.sep)[-1] not in ('', '..'):
                out.append(child)
            pos += ln
        return out

    def walk(self):
        todo = [self.root]
        while todo:
            e = todo.pop(0)
            if e.path:
                yield e
            if e.is_dir:
                todo.extend(self.children(e))

    def file_bytes(self, entry):
        return self.d[entry.extent * SECTOR:entry.extent * SECTOR + entry.size]


def _exact_exists(path):
    parent = os.path.dirname(path) or '.'
    try:
        return os.path.basename(path) in os.listdir(parent)
    except OSError:
        return False


def extract(iso_path, out):
    iso = ISO(iso_path)
    entries = list(iso.walk())
    os.makedirs(out, exist_ok=True)
    dirs = []
    count = 0
    for e in entries:
        parts = e.path.split(os.sep)
        if any(p in ('', '.', '..') for p in parts):
            raise RuntimeError(f'unsafe ISO path {e.path!r}')
        dst = os.path.join(out, e.path)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        perm = stat.S_IMODE(e.mode)
        if e.is_dir:
            os.makedirs(dst, exist_ok=True)
            dirs.append((dst, perm, e.mtime))
        elif e.is_symlink:
            if _exact_exists(dst):
                os.unlink(dst)
            elif os.path.lexists(dst):
                # Case-insensitive host filesystems already make the lowercase
                # command aliases unnecessary; do not unlink the differing-case
                # command file they appear to name.
                count += 1
                continue
            os.symlink(e.target, dst)
        else:
            if os.path.lexists(dst):
                os.unlink(dst)
            tmp = dst + '.part'
            with open(tmp, 'wb') as f:
                f.write(iso.file_bytes(e))
            os.chmod(tmp, perm)
            os.replace(tmp, dst)
            if e.mtime is not None:
                os.utime(dst, (e.mtime, e.mtime), follow_symlinks=False)
        count += 1
    for dst, perm, mtime in reversed(dirs):
        os.chmod(dst, perm)
        if mtime is not None:
            os.utime(dst, (mtime, mtime), follow_symlinks=False)
    return count
