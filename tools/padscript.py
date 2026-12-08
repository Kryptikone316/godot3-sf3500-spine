#!/usr/bin/env python3
"""padscript.py "start:end:period:maskhex[,...]" -> PT_PAD string (taps: down 100 ms, up)"""
import sys
ev=[]
for part in sys.argv[1].split(','):
    a,b,p,m=part.split(':'); a,b,p=int(a),int(b),int(p)
    t=a
    while t<b:
        ev.append((t,m)); ev.append((t+100,'0')); t+=p
ev.sort(key=lambda e:e[0])
print(','.join('%d:%s'%e for e in ev))
