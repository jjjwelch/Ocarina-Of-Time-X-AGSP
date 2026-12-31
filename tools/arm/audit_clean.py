#!/usr/bin/env python3
"""audit_clean.py ROM [ROM2...] -- nothing of the ROM may be in the repository: every file git would publish is searched for the ROM's own bytes
(runs of 64 that aren't one value over and over) and for the names the converted data has. Exit status 1 if there is something."""
import os, subprocess, sys
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..'); os.chdir(root)
N, have = 64, set()
for p in sys.argv[1:]:
    rom = open(p, 'rb').read(); two = bytearray(rom); two[0::2], two[1::2] = rom[1::2], rom[0::2]
    for r in (rom, bytes(two)):
        have.update(hash(r[i:i + N]) for i in range(0, len(r) - N, N) if len(set(r[i:i + N])) > 8)
bad = 0
for f in subprocess.run(['git', 'ls-files', '-co', '--exclude-standard', '-z'], capture_output=True).stdout.decode().split('\0'):
    if not f or not os.path.isfile(f): continue
    if f.lower().endswith(('.z64', '.n64', '.v64', '.wad', '.tex', '.lmp', '.opus', '.arm')) or f.startswith(('data/', 'build/')): print('name :', f); bad += 1; continue
    b = open(f, 'rb').read()
    n = sum(hash(b[i:i + N]) in have for i in range(len(b) - N))
    if n: print('bytes:', f, n); bad += 1
print('clean' if not bad else '%d to look at' % bad); sys.exit(bad > 0)
