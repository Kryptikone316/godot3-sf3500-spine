#!/usr/bin/env python3
"""List / extract a Godot 3.x .pck (format v1). usage: pckx.py list|extract file.pck [outdir]"""
import struct,sys,os
def read(p):
    f=open(p,'rb'); assert f.read(4)==b'GDPC'
    ver,maj,mnr,rev=struct.unpack('<4I',f.read(16)); f.read(64)
    n,=struct.unpack('<I',f.read(4)); out=[]
    for _ in range(n):
        l,=struct.unpack('<I',f.read(4)); path=f.read(l).rstrip(b'\0').decode()
        off,size=struct.unpack('<QQ',f.read(16)); md5=f.read(16); out.append((path,off,size))
    return f,(ver,maj,mnr,rev),out
if __name__=='__main__':
    f,v,files=read(sys.argv[2]); print('pck',v,len(files),'files',file=sys.stderr)
    if sys.argv[1]=='list':
        for p,o,s in files: print(s,p)
    else:
        for p,o,s in files:
            d=os.path.join(sys.argv[3],p.replace('res://','')); os.makedirs(os.path.dirname(d),exist_ok=True)
            f.seek(o); open(d,'wb').write(f.read(s))
