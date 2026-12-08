#!/usr/bin/env python3
"""contact sheet: sheet.py out.png in1.png in2.png ... (2 columns, cropped to the 480x432 game area)"""
import sys
from PIL import Image
out=sys.argv[1]; ims=[Image.open(p).convert('RGB').crop((80,24,560,456)) for p in sys.argv[2:]]
cols=2; rows=(len(ims)+1)//2
sh=Image.new('RGB',(cols*484,rows*436),(60,0,60))
for i,im in enumerate(ims): sh.paste(im,((i%cols)*484,(i//cols)*436))
sh.save(out)
