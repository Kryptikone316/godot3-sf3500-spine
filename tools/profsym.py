#!/usr/bin/env python3
"""profsym.py log.txt unstripped-binary [nm] [top]
Turn the "pt: pc" lines of a PT_PROFILE run into the busiest functions per phase."""
import bisect, collections, subprocess, sys

log, binary = sys.argv[1], sys.argv[2]
nm = sys.argv[3] if len(sys.argv) > 3 else "nm"
top = int(sys.argv[4]) if len(sys.argv) > 4 else 30
syms = []
for line in subprocess.run([nm, "-C", "-n", "--defined-only", binary], capture_output=True, text=True, check=True).stdout.splitlines():
    p = line.split(" ", 2)
    if len(p) == 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2]))
addrs = [a for a, _ in syms]

def name(module, off):
    if module != "program" and not module.startswith("diverdown") and not binary.endswith(module):
        return "[%s]" % module
    i = bisect.bisect_right(addrs, off) - 1
    return syms[i][1] if i >= 0 else "?"

phases = []
for line in open(log, errors="replace"):
    if line.startswith("pt: prof "):
        phases.append((line.strip()[9:], []))
    elif line.startswith("pt: pc ") and phases:
        _, _, module, off, a, b = line.split()
        phases[-1][1].append((name(module, int(off, 16)), int(a), int(b)))
for title, rows in phases:
    print("== " + title)
    for col, who in ((0, "main thread"), (1, "other threads (sound)")):
        c = collections.Counter()
        for fn, a, b in rows:
            c[fn] += (a, b)[col]
        total = sum(c.values())
        if not total:
            continue
        print("  -- %s, %d samples listed" % (who, total))
        for fn, v in c.most_common(top):
            if v:
                print("  %5.1f%%  %s" % (100.0 * v / total, fn[:130]))
