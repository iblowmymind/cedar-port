#!/usr/bin/env python3
"""
mkkeyboard.py - generate a GlobalView keyboard description for today's X servers.

GVX's [Keyboard Mapping] files bind Star keys to raw X keycodes of the vendor X servers
of the 1990s (Sun, IBM AIX, SGI).  Modern X.Org servers use evdev keycodes, so GVX finds
no matching keyboard (MappableKeysImpl.InitKeyMappings probes XKeysymToKeycode(Return))
and runs without key mappings, which leaves the soft-key count at 0 and crashes keyboard
setup.  This tool converts a vendor file to evdev keycodes through XKB key names:

  vendor keycode --(xkb keycodes of that server)--> <KEYNAME> --(xkb evdev)--> keycode

  mkkeyboard.py SRC.data SRC_XKB_KEYCODES OUT.data [TYPING.data TYPING_XKB_KEYCODES] [--target xquartz]
  e.g. mkkeyboard.py IBMUS101Keyboard.data 'ibm(rs6k-101)' LinuxPC101Keyboard.data \
                     SunType5Keyboard.data 'sun(type6)'

--target xquartz writes XQuartz (macOS) keycodes instead of evdev ones: XQuartz reports a
key's macOS virtual keycode + 8 (kVK_Return 0x24 -> 44).  The xkb keycode tables come from
the host (/usr/share/X11/xkb/keycodes) or, where it has none (macOS), from tools/xkb.

The Star key names in these files are positions in a keyboard layout (the header's
KeyboardType/LayoutID), not legends: with the Sun Type 4 layout (LayoutID 0) that the IBM
file declares, the logged-on user's keyboard has no colon on shift+semicolon and gives
"[" on the backslash key.  The optional TYPING file supplies the main typing block and the
LayoutID instead: the Sun Type 5 keyboard is a PC-style layout (LayoutID 33), so a PC key
gets the station a Type 5 user had at the same position.  Non-typing keys are then
reassigned to gvx-port's modern layout (MODERN_LAYOUT_SLOTS): F1-F10 are the Type 5
soft keys, F11/F12 are OPEN/PROPS, Escape is STOP, and the editing cluster is
AGAIN/SAME/COPY over DELETE/FIND/MOVE.

GVX selects the generated file through its XR_KEYBOARD environment variable.
"""
import re, sys, os

XKB = '/usr/share/X11/xkb/keycodes'
if not os.path.exists(os.path.join(XKB, 'evdev')):
    XKB = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'xkb')

# XKB key name -> macOS virtual keycode (Carbon kVK_*, ANSI layout); XQuartz keycode = kVK + 8
MAC_KVK = {
    'AC01': 0x00, 'AC02': 0x01, 'AC03': 0x02, 'AC04': 0x03, 'AC06': 0x04, 'AC05': 0x05, 'AB01': 0x06,
    'AB02': 0x07, 'AB03': 0x08, 'AB04': 0x09, 'LSGT': 0x0A, 'AB05': 0x0B, 'AD01': 0x0C, 'AD02': 0x0D,
    'AD03': 0x0E, 'AD04': 0x0F, 'AD06': 0x10, 'AD05': 0x11, 'AE01': 0x12, 'AE02': 0x13, 'AE03': 0x14,
    'AE04': 0x15, 'AE06': 0x16, 'AE05': 0x17, 'AE12': 0x18, 'AE09': 0x19, 'AE07': 0x1A, 'AE11': 0x1B,
    'AE08': 0x1C, 'AE10': 0x1D, 'AD12': 0x1E, 'AD09': 0x1F, 'AD07': 0x20, 'AD11': 0x21, 'AD08': 0x22,
    'AD10': 0x23, 'RTRN': 0x24, 'AC09': 0x25, 'AC07': 0x26, 'AC11': 0x27, 'AC08': 0x28, 'AC10': 0x29,
    'BKSL': 0x2A, 'AB08': 0x2B, 'AB10': 0x2C, 'AB06': 0x2D, 'AB07': 0x2E, 'AB09': 0x2F, 'TAB': 0x30,
    'SPCE': 0x31, 'TLDE': 0x32, 'BKSP': 0x33, 'ESC': 0x35, 'RWIN': 0x36, 'LWIN': 0x37, 'LFSH': 0x38,
    'CAPS': 0x39, 'LALT': 0x3A, 'LCTL': 0x3B, 'RTSH': 0x3C, 'RALT': 0x3D, 'RCTL': 0x3E, 'FK17': 0x40,
    'KPDL': 0x41, 'KPMU': 0x43, 'KPAD': 0x45, 'NMLK': 0x47, 'KPDV': 0x4B, 'KPEN': 0x4C, 'KPSU': 0x4E,
    'FK18': 0x4F, 'FK19': 0x50, 'KPEQ': 0x51, 'KP0': 0x52, 'KP1': 0x53, 'KP2': 0x54, 'KP3': 0x55,
    'KP4': 0x56, 'KP5': 0x57, 'KP6': 0x58, 'KP7': 0x59, 'FK20': 0x5A, 'KP8': 0x5B, 'KP9': 0x5C,
    'FK05': 0x60, 'FK06': 0x61, 'FK07': 0x62, 'FK03': 0x63, 'FK08': 0x64, 'FK09': 0x65, 'FK11': 0x67,
    'FK13': 0x69, 'FK16': 0x6A, 'FK14': 0x6B, 'FK10': 0x6D, 'FK12': 0x6F, 'FK15': 0x71, 'INS': 0x72,
    'HOME': 0x73, 'PGUP': 0x74, 'DELE': 0x75, 'FK04': 0x76, 'END': 0x77, 'FK02': 0x78, 'PGDN': 0x79,
    'FK01': 0x7A, 'LEFT': 0x7B, 'RGHT': 0x7C, 'DOWN': 0x7D, 'UP': 0x7E,
}
XQUARTZ = {k: v + 8 for k, v in MAC_KVK.items()}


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


# Physical-slot names used by the modern layout tables below.  The slots are
# positions on a contemporary PC/Mac keyboard; the values are XKB key names.
SLOT_XKB = {
    'esc': 'ESC', 'backquote': 'TLDE', 'backspace': 'BKSP', 'delete': 'BKSP',
    'tab': 'TAB', 'backslash': 'BKSL', 'caps': 'CAPS', 'enter': 'RTRN',
    'return': 'RTRN', 'lshift': 'LFSH', 'rshift': 'RTSH', 'lctrl': 'LCTL',
    'control': 'LCTL', 'rctrl': 'RCTL', 'rcontrol': 'RCTL', 'lalt': 'LALT',
    'loption': 'LALT', 'ralt': 'RALT', 'roption': 'RALT', 'lcommand': 'LWIN',
    'rcommand': 'RWIN', 'space': 'SPCE',
    'f1': 'FK01', 'f2': 'FK02', 'f3': 'FK03', 'f4': 'FK04', 'f5': 'FK05',
    'f6': 'FK06', 'f7': 'FK07', 'f8': 'FK08', 'f9': 'FK09', 'f10': 'FK10',
    'f11': 'FK11', 'f12': 'FK12', 'print': 'PRSC', 'scroll': 'SCLK', 'pause': 'PAUS',
    'insert': 'INS', 'home': 'HOME', 'pageup': 'PGUP', 'deleteforward': 'DELE',
    'end': 'END', 'pagedown': 'PGDN', 'up': 'UP', 'down': 'DOWN', 'left': 'LEFT',
    'right': 'RGHT', 'numlock': 'NMLK', 'kpdivide': 'KPDV', 'kpmultiply': 'KPMU',
    'kpminus': 'KPSU', 'kpplus': 'KPAD', 'kpenter': 'KPEN', 'kpdecimal': 'KPDL',
    'kp0': 'KP0', 'kp1': 'KP1', 'kp2': 'KP2', 'kp3': 'KP3', 'kp4': 'KP4',
    'kp5': 'KP5', 'kp6': 'KP6', 'kp7': 'KP7', 'kp8': 'KP8', 'kp9': 'KP9',
}

# gvx-port's modern layout.  F1-F10 are the Type 5 soft keys, F11/F12 are
# OPEN/PROPS, Escape is STOP, and the editing cluster is AGAIN/SAME/COPY
# over DELETE/FIND/MOVE.  Values are slots in SLOT_XKB.
MODERN_LAYOUT_SLOTS = {
    'evdev': {
        'SYSTEMBIT': 'esc',
        'TF1': 'f1', 'TF2': 'f2', 'TF3': 'f3', 'TF4': 'f4', 'TF5': 'f5',
        'TF6': 'f6', 'TF7': 'f7', 'TF8': 'f8', 'TF9': 'f9', 'TF10': 'f10',
        'LF7': 'f11', 'LF3': 'f12', 'LF4': 'print', 'ESC': 'pause',
        'GRAVE': 'backquote', 'BACKSLASH': 'backslash', 'BACKSPACE': 'backspace',
        'TAB': 'tab', 'CAPSLOCK': 'caps', 'RET': 'enter', 'LEFTSHIFT': 'lshift',
        'RIGHTSHIFT': 'rshift', 'LEFTCTRL': 'lctrl', 'LEFTMETABIT': 'lalt',
        'SPACE': 'space', 'RIGHTMETABIT': 'ralt', 'GRAPH': 'rctrl',
        'LF2': 'insert', 'LF8': 'home', 'LF6': 'pageup', 'DELETE': 'deleteforward',
        'LF9': 'end', 'LF10': 'pagedown',
        'HOLE02': 'up', 'HOLE04': 'down', 'HOLE74': 'left', 'HOLE4B': 'right',
        'BF16': 'numlock', 'RF5': 'kpdivide', 'RF6': 'kpmultiply', 'BF15': 'kpminus',
        'RF7': 'kp7', 'UPARROW': 'kp8', 'RF9': 'kp9', 'BF14': 'kpplus',
        'LEFTARROW': 'kp4', 'RF11': 'kp5', 'RIGHTARROW': 'kp6',
        'RF13': 'kp1', 'DOWNARROW': 'kp2', 'RF15': 'kp3', 'BF11': 'kpenter',
        'BF8': 'kp0', 'BF10': 'kpdecimal',
    },
    'xquartz': {
        'SYSTEMBIT': 'esc',
        'TF1': 'f1', 'TF2': 'f2', 'TF3': 'f3', 'TF4': 'f4', 'TF5': 'f5',
        'TF6': 'f6', 'TF7': 'f7', 'TF8': 'f8', 'TF9': 'f9', 'TF10': 'f10',
        'LF7': 'f11', 'LF3': 'f12', 'LF4': 'rcommand',
        'GRAVE': 'backquote', 'BACKSLASH': 'backslash', 'BACKSPACE': 'delete',
        'TAB': 'tab', 'CAPSLOCK': 'caps', 'RET': 'return', 'LEFTSHIFT': 'lshift',
        'RIGHTSHIFT': 'rshift', 'LEFTCTRL': 'control', 'LEFTMETABIT': 'loption',
        'SPACE': 'space', 'RIGHTMETABIT': 'roption', 'GRAPH': 'rcontrol',
        'LF2': 'insert', 'LF8': 'home', 'LF6': 'pageup', 'DELETE': 'deleteforward',
        'LF9': 'end', 'LF10': 'pagedown',
        'HOLE02': 'up', 'HOLE04': 'down', 'HOLE74': 'left', 'HOLE4B': 'right',
        'BF16': 'numlock', 'RF5': 'kpdivide', 'RF6': 'kpmultiply', 'BF15': 'kpminus',
        'RF7': 'kp7', 'UPARROW': 'kp8', 'RF9': 'kp9', 'BF14': 'kpplus',
        'LEFTARROW': 'kp4', 'RF11': 'kp5', 'RIGHTARROW': 'kp6',
        'RF13': 'kp1', 'DOWNARROW': 'kp2', 'RF15': 'kp3', 'BF11': 'kpenter',
        'BF8': 'kp0', 'BF10': 'kpdecimal',
    },
}

# Positions present in the vendor descriptions but deliberately left unbound in
# the modern layout.
MODERN_UNASSIGNED = {
    'LF5', 'LF16', 'ALT', 'TF11', 'TF12', 'RF1', 'RF2', 'RF3', 'RF4', 'BF13',
    'HOLE34', 'HOLE4A', 'HOLE60', 'HOLE7B', 'LINEFEED', 'COMPOSE',
}


# GVX reserves the first NumberOfUnused soft-key slots for fixed keys and
# starts application labels after them.  Put OPEN/PROPS in those fixed slots;
# the ten TF slots then line up with their displayed labels and click triggers.
MODERN_SOFTKEY_TRIGGERS = ['LF7', 'LF3'] + [f'TF{i}' for i in range(1, 11)]
MODERN_SOFTKEY_GAPS = [9, 9, 17, 9, 9, 9, 17, 9, 9, 9, 17, 9]


def modern_softkey_section():
    lines = [
        '[SoftKeys]',
        'NumberOfKeys: 10',
        f'NumberOfUnused: {len(MODERN_SOFTKEY_TRIGGERS) - 10}',
    ]
    for gap, trigger in zip(MODERN_SOFTKEY_GAPS, MODERN_SOFTKEY_TRIGGERS):
        lines += [f'GapWidth: {gap}', 'KeyWidth: 59', f'Trigger: {trigger}']
    lines.append('GapWidth: 9')
    return lines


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
    args = sys.argv[1:]
    target = 'evdev'
    if '--target' in args:
        i = args.index('--target')
        target = args[i + 1]
        del args[i:i + 2]
    sys.argv[1:] = args
    src, src_spec, out = args[0:3]
    typing, typing_layout = ({}, None)
    if len(args) >= 5:
        typing, typing_layout = typing_stations(args[3], args[4])
    scodes, _ = load_keycodes(src_spec)
    ecodes, ealiases = load_keycodes('evdev')
    if target == 'xquartz':
        ecodes = dict(XQUARTZ)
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
    layout = MODERN_LAYOUT_SLOTS.get(target)
    if layout:
        controlled = (set(MODERN_LAYOUT_SLOTS['evdev']) |
                      set(MODERN_LAYOUT_SLOTS['xquartz']) | MODERN_UNASSIGNED)
        soft_start = res.index('[SoftKeys]')
        soft_end = res.index('[Mouse Buttons]')
        res = res[:soft_start] + modern_softkey_section() + [''] + res[soft_end:]
        start = res.index('[Keyboard Mapping]')
        filtered = []
        for ln in res[start + 1:]:
            if not ln.strip():
                continue  # GVX stops reading [Keyboard Mapping] at a blank line
            m = re.match(r'^\s*(?:--\s*)?([A-Z0-9]+)\s*:', ln)
            if m and m.group(1) in controlled:
                continue
            filtered.append(ln)
        res = res[:start + 1] + filtered

        owners = {}
        for ln in filtered:
            m = re.match(r'^\s*([A-Z0-9]+)\s*:\s*(\d+)\b', ln)
            if m:
                owners[int(m.group(2))] = m.group(1)
        for logical, slot in layout.items():
            xkb = SLOT_XKB[slot]
            code = None
            for n in (xkb, ealiases.get(xkb), galiases.get(xkb)):
                if n and n in ecodes:
                    code = ecodes[n]
                    break
            if code is None:
                raise SystemExit(f'{target}: no keycode for modern layout slot {slot} <{xkb}>')
            if code in owners:
                raise SystemExit(f'{target}: modern layout key {logical} conflicts with {owners[code]} at keycode {code}')
            owners[code] = logical
            res.append(f'{logical}: {code}\t-- <{xkb}> (modern {target} layout)')
        done = sum(1 for ln in res[start + 1:] if re.match(r'^\s*[A-Z0-9]+\s*:\s*\d+\b', ln))
        missing = [k for k in missing if k not in layout]

    hdr = [f'-- Generated by gvx-port tools/mkkeyboard.py from {os.path.basename(src)}',
           f'-- (X keycodes {src_spec} -> {target}, via XKB key names) for '
           + ('XQuartz (macOS).' if target == 'xquartz' else 'modern X.Org servers.')]
    open(out, 'wb').write((nl.join(hdr + res)).encode('latin-1'))
    print(f'{out}: {done} keys mapped, {len(missing)} without a target key: {" ".join(missing)}')


if __name__ == '__main__':
    main()
