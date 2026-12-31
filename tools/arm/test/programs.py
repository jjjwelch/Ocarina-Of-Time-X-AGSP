#!/usr/bin/env python3
# programs.py LOG... -- adds the shaders that these runs built during play to arm/src/gpu_programs.inc (they are built at the start then)
import os, re, sys
inc = os.path.join(os.path.dirname(os.path.abspath(__file__)), '../../../arm/src/gpu_programs.inc')
find = lambda t: {(int(a), int(b, 16), int(c, 16)) for a, b, c in re.findall(r'\{ (\d+), (0x[0-9a-f]+), (0x[0-9a-f]+) \}', t)}
have = find(open(inc).read()); new = set().union(*[find(open(f, errors='replace').read()) for f in sys.argv[1:]]) - have
open(inc, 'w').write(''.join('    { %d, 0x%x, 0x%x },\n' % k for k in sorted(have | new)))
print(len(have | new), 'shaders, new:', len(new))
