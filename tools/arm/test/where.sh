#!/bin/sh
# where.sh PROGRAM LOG: names for the addresses of a CRASH report
arm-linux-gnueabihf-nm -n "$1" | grep -i " t " > /tmp/where.syms
grep -a CRASH "$2" | cut -c1-200 | head -4
for a in $(grep -a CRASH "$2" | grep -o "\b20[0-9a-f]\{6\}\b" | head -80); do awk -v a=$a '$1<=a{l=$0} END{print a,l}' /tmp/where.syms; done | grep -v " _end\| __bss\|__end" | uniq -f1 | head -25
