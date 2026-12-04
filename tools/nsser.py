#!/usr/bin/env python3
"""Explore/parse Xerox GVX serialized NS file containers (.17ee magic)."""
import sys, struct

def octal(b):
    s = b.split(b'\0')[0].strip()
    return int(s, 8) if s else 0

def walk(d, verbose=True):
    off = 0
    out = []
    while off + 1024 <= len(d):
        ns = d[off:off+512]
        th = d[off+512:off+1024]
        if ns[:2] != b'\x17\xee':
            print(f"stop at {off:#x}: {ns[:8].hex()}")
            break
        name = th[:100].split(b'\0')[0].decode('latin1')
        size = octal(th[124:136]); typ = th[156:157]
        out.append((off, name, size, typ, ns))
        if verbose:
            nslen = struct.unpack('>I', ns[8:12])[0]
            print(f"{off:#09x} type={typ} size={size:8d} nslen={nslen:8d} {name}")
        off += 1024 + ((size + 511)//512)*512
    return out

if __name__ == '__main__':
    walk(open(sys.argv[1], 'rb').read())
