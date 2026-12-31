#!/usr/bin/env python3
"""prof.py PROGRAM prof.txt [N] -- where the time went (SB_PROF, testsdl.c), by function."""
import bisect, collections, re, subprocess, sys
exe, pt = sys.argv[1:3]; run = lambda *a: subprocess.run(a, capture_output=True, text=True).stdout
sy = [(int(x[0], 16), x[2]) for x in (l.split() for l in run('arm-linux-gnueabihf-nm', '-n', exe).splitlines()) if len(x) == 3 and x[1] in 'tTwW' and not x[2].startswith('$')]
ks = [a for a, n in sy]; lo = min(int(m, 16) for m in re.findall(r'LOAD\s+\S+\s+(0x\w+)', run('arm-linux-gnueabihf-readelf', '-lW', exe)))
c = collections.Counter()
for l in open(pt):
    a, n = l.split(); a = int(a, 16)
    c['(outside)' if a == 0 else sy[bisect.bisect_right(ks, a + lo + 8) - 1][1]] += int(n)
t = sum(c.values()); print('samples', t)
for k, v in c.most_common(int(sys.argv[3]) if len(sys.argv) > 3 else 30): print('%5.1f%% %s' % (100 * v / t, k))
