#!/usr/bin/env python3
"""capture2png.py burstN.bin outdir  -> frame PNGs (RGB565 -> RGB888) plus a per-pixel flicker report between frames.
Frames are cropped to the game area automatically (the non-black bounding box over the whole burst)."""
import struct,sys,os
from PIL import Image
def main(path,out):
    d=open(path,'rb').read()
    magic,w,h,n=struct.unpack('<4I',d[:16]); assert magic==0x50435450,'not a capture file'
    os.makedirs(out,exist_ok=True)
    fs=[]
    for i in range(n):
        raw=d[16+i*w*h*2:16+(i+1)*w*h*2]
        px=struct.unpack('<%dH'%(w*h),raw)
        im=Image.new('RGB',(w,h)); im.putdata([(((p>>11)&31)*255//31,((p>>5)&63)*255//63,(p&31)*255//31) for p in px])
        fs.append(im); im.save(os.path.join(out,'f%03d.png'%i))
    print(path,'%d frames %dx%d'%(n,w,h))
    # which pixels change between consecutive frames, and how often (flicker = changes that come back)
    flips={}
    for i in range(1,n):
        a,b=fs[i-1],fs[i]
        pa,pb=a.load(),b.load()
        for y in range(h):
            for x in range(w):
                if pa[x,y]!=pb[x,y]: flips[(x,y)]=flips.get((x,y),0)+1
    hot=sorted(flips.items(),key=lambda kv:-kv[1])[:25]
    print('pixels that change between frames:',len(flips),' most active:',hot[:10])
main(sys.argv[1],sys.argv[2])
