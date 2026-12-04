#!/usr/bin/env python3
"""Find embedded ELF objects in GVX package files; report type/size and optionally extract."""
import sys, os, struct
def scan(path, outdir=None):
    d = open(path,'rb').read()
    res=[]; i=0
    while True:
        i = d.find(b'\x7fELF', i)
        if i < 0: break
        h = d[i:i+52]
        if len(h)<52 or h[4]!=1 or h[5]!=2: i+=4; continue
        (etype, emach, ever, eentry, ephoff, eshoff, eflags, eehsize, ephentsize, ephnum, eshentsize, eshnum, eshstrndx) = struct.unpack('>HHIIIIIHHHHHH', h[16:52])
        if emach != 2 or ever != 1: i+=4; continue
        end = eshoff + eshnum*eshentsize
        # account for sections after SHT
        for k in range(eshnum):
            sh = d[i+eshoff+k*40:i+eshoff+k*40+40]
            if len(sh)<40: break
            _,typ,_,_,off,sz,_,_,_,_ = struct.unpack('>IIIIIIIIII', sh)
            if typ != 8: end = max(end, off+sz)
        res.append((i, etype, end))
        if outdir:
            os.makedirs(outdir, exist_ok=True)
            open(os.path.join(outdir, f"{os.path.basename(path)}@{i:x}.o"),'wb').write(d[i:i+end])
        i += 4
    return res
if __name__=='__main__':
    out = sys.argv[2] if len(sys.argv)>2 else None
    for root,_,files in os.walk(sys.argv[1]):
        for f in files:
            p=os.path.join(root,f)
            if os.path.getsize(p)<64: continue
            r=scan(p, os.path.join(out, os.path.relpath(root, sys.argv[1])) if out else None)
            for (o,t,e) in r:
                if t==1: print(f"{p}\t{o:#x}\tREL\t{e}")
