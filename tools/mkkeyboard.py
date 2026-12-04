#!/usr/bin/env python3
"""
mkkeyboard.py - generate a GlobalView keyboard description for today's X servers.

GVX's [Keyboard Mapping] files bind Star keys to raw X keycodes of the vendor X servers
of the 1990s (Sun, IBM AIX, SGI).  Modern X.Org servers use evdev keycodes, so GVX finds
no matching keyboard (MappableKeysImpl.InitKeyMappings probes XKeysymToKeycode(Return))
and runs without key mappings, which leaves the soft-key count at 0 and crashes keyboard
setup.  This tool converts a vendor file to evdev keycodes through XKB key names:

  vendor keycode --(xkb keycodes of that server)--> <KEYNAME> --(xkb evdev)--> keycode

  mkkeyboard.py SRC.data SRC_XKB_KEYCODES OUT.data [TYPING.data TYPING_XKB_KEYCODES]
  e.g. mkkeyboard.py IBMUS101Keyboard.data 'ibm(rs6k-101)' LinuxPC101Keyboard.data \
                     SunType5Keyboard.data 'sun(type6)'

The Star key names in these files are positions in a keyboard layout (the header's
KeyboardType/LayoutID), not legends: with the Sun Type 4 layout (LayoutID 0) that the IBM
file declares, the logged-on user's keyboard has no colon on shift+semicolon and gives
"[" on the backslash key.  The optional TYPING file supplies the main typing block and the
LayoutID instead: the Sun Type 5 keyboard is a PC-style layout (LayoutID 33), so a PC key
gets the station a Type 5 user had at the same position.  Function and editing keys keep
the SRC assignments (the PC has no Sun left-hand function keys).

GVX selects the generated file through its XR_KEYBOARD environment variable.
"""
import re, sys, os

XKB = '/usr/share/X11/xkb/keycodes'


def load_keycodes(spec, seen=None):
    """Parse an xkb_keycodes section ("file(section)" or "file") into {name: code}."""
    seen = seen or set()
    m = re.match(r'([^()]+)(?:\(([^)]+)\))?$', spec)
    fname, sect = m.group(1), m.group(2)
    text = open(os.path.join(XKB, fname)).read()
    text = re.sub(r'//[^\n]*', '', text)
    blocks = re.findall(r'((?:default\s+)?(?:partial\s+)?xkb_keycodes\s+"([^"]+)"\s*\{(.*?)\n\};)', text, re.S)
    body = None
    for whole, name, b in blocks:
        if (sect is None and 'default' in whole.split('xkb_keycodes')[0]) or name == sect:
            body = b
            break
    if body is None:
        raise SystemExit(f'no xkb_keycodes section {spec}')
    codes, aliases = {}, {}
    for inc in re.findall(r'include\s+"([^"]+)"', body):
        for part in inc.split('+'):
            if part not in seen:
                seen.add(part)
                sub, sal = load_keycodes(part, seen)
                codes.update(sub)
                aliases.update(sal)
    for k, v in re.findall(r'<([A-Za-z0-9_+-]+)>\s*=\s*(\d+)\s*;', body):
        codes[k] = int(v)
    for a, k in re.findall(r'alias\s+<([A-Za-z0-9_+-]+)>\s*=\s*<([A-Za-z0-9_+-]+)>\s*;', body):
        aliases[a] = k
    return codes, aliases


TYPING_BLOCK = re.compile(r'^(TLDE|BKSL|ESC|AE\d\d|AD\d\d|AC\d\d|AB\d\d|LSGT|SPCE)$')


def typing_stations(path, spec):
    """{xkb key name: station} for the typing block of another vendor file, and its LayoutID"""
    codes, _ = load_keycodes(spec)
    by_code = {}
    for name, code in codes.items():
        by_code.setdefault(code, name)
    raw = open(path, 'rb').read().decode('latin-1').replace('\r\n', '\n').replace('\r', '\n')
    st, layout, section = {}, None, None
    for ln in raw.split('\n'):
        s = ln.strip()
        if s.startswith('[') and s.endswith(']'):
            section = s
        m = re.match(r'^LayoutID:\s*(\d+)', s)
        if m and section == '[Header]':
            layout = m.group(1)
        m = re.match(r'^\s*([A-Z0-9]+):\s*([0-9A-Fa-f]+H?)', ln)
        if section == '[Keyboard Mapping]' and m:
            v = m.group(2)
            name = by_code.get(int(v[:-1], 16) if v.upper().endswith('H') else int(v))
            if name and TYPING_BLOCK.match(name):
                st[name] = m.group(1)
    return st, layout


def main():
    src, src_spec, out = sys.argv[1:4]
    typing, typing_layout = ({}, None)
    if len(sys.argv) >= 6:
        typing, typing_layout = typing_stations(sys.argv[4], sys.argv[5])
    scodes, _ = load_keycodes(src_spec)
    ecodes, ealiases = load_keycodes('evdev')
    galiases = {}
    try:
        _, galiases = load_keycodes('aliases(qwerty)')
    except SystemExit:
        pass
    by_code = {}
    for name, code in scodes.items():
        by_code.setdefault(code, name)

    def to_evdev(code):
        name = by_code.get(code)
        if name is None:
            return None, None
        for n in (name, ealiases.get(name), galiases.get(name)):
            if n and n in ecodes:
                return ecodes[n], name
        return None, name

    raw = open(src, 'rb').read().decode('latin-1')
    nl = '\r\n' if '\r\n' in raw else ('\r' if '\r' in raw and '\n' not in raw else '\n')
    lines = raw.replace('\r\n', '\n').replace('\r', '\n').split('\n')
    res, section, done, missing = [], None, 0, []
    for ln in lines:
        s = ln.strip()
        if s.startswith('[') and s.endswith(']'):
            section = s
        m = re.match(r'^(\s*)([A-Z0-9]+):\s*([0-9A-Fa-f]+H?)(\s*(--.*)?)$', ln)
        if section == '[Keyboard Mapping]' and m:
            v = m.group(3)
            code = int(v[:-1], 16) if v.upper().endswith('H') else int(v)
            ev, name = to_evdev(code)
            if name and TYPING_BLOCK.match(name) and typing:
                continue   # the typing block comes from the TYPING file (below)
            if ev is None:
                res.append(f'-- {m.group(2)}: (vendor keycode {code} <{name}> has no evdev key)')
                missing.append(m.group(2))
                continue
            res.append(f'{m.group(1)}{m.group(2)}: {ev}\t-- <{name}> (was {v})')
            done += 1
            continue
        if typing_layout and section == '[Header]' and re.match(r'^LayoutID:', s):
            ln = f'LayoutID: {typing_layout}'
        res.append(ln)
        if s == '[Keyboard Mapping]' and typing:
            for name, station in sorted(typing.items()):
                for n in (name, ealiases.get(name), galiases.get(name)):
                    if n and n in ecodes:
                        res.append(f'{station}: {ecodes[n]}\t-- <{name}> (typing block from {os.path.basename(sys.argv[4])})')
                        done += 1
                        break
    hdr = [f'-- Generated by gvx-port tools/mkkeyboard.py from {os.path.basename(src)}',
           f'-- (X keycodes {src_spec} -> evdev, via XKB key names) for modern X.Org servers.']
    open(out, 'wb').write((nl.join(hdr + res)).encode('latin-1'))
    print(f'{out}: {done} keys mapped, {len(missing)} without an evdev key: {" ".join(missing)}')


if __name__ == '__main__':
    main()
