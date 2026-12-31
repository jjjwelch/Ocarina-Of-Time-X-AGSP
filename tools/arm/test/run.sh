#!/bin/bash
# run.sh BIN NAME SECONDS -- one run of a link_test.py program under qemu-arm, in $RUNS/NAME (default /dev/shm/oot/run): oot.log, out.txt, shots/.
# INI="a=1 b=2" lines of oot.ini; SAVE=a save folder to start from; SB_*: testsdl.c, testgame.c. T=n: that many lines of the output are shown.
# QEMU_LD_PREFIX: an ARM hard-float root with Mesa (Ubuntu's armhf libegl1 libegl-mesa0 libgles2 libgl1-mesa-dri unpacked).
r=${RUNS:-/dev/shm/oot/run}/$2; here=$(cd "$(dirname "$0")/../../.." && pwd)
mkdir -p "$r/shots" "$r/save/Save"; find "$r/shots" "$r/save/Save" -type f -delete 2>/dev/null; rm -f "$r/oot.log" "$r/prof.txt" "$r/shipofharkinian.json"
cp "$1" "$r/oot.arm"; for f in oot.o2r soh.o2r; do ln -sfn "${DATA:-$here/data}/$f" "$r/$f"; done
[ -n "$SAVE" ] && cp "$SAVE"/* "$r/save/Save/"
{ echo "testclock=1"; for k in $INI; do echo "$k"; done; } > "$r/oot.ini"
so=$here/build-arm/stub/libasound.so.2; src=$here/tools/arm/test/alsastub.c; mkdir -p "$here/build-arm/stub"
[ "$so" -nt "$src" ] || python3 -m ziglang cc -target arm-linux-gnueabihf.2.29 -mcpu=cortex_a7 -O1 -w -shared -Wl,-soname,libasound.so.2 -o "$so" "$src"
cp -f "$here/build-arm/link/libmali.so.1" "$here/build-arm/stub/"
cd "$r" || exit 1
export QEMU_LD_PREFIX=${QEMU_LD_PREFIX:-/root/arm/root} LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=${GALLIUM_DRIVER:-softpipe} SB_SHOTDIR=shots
timeout -s KILL "$3" qemu-arm -E LD_LIBRARY_PATH="$here/build-arm/stub" ./oot.arm > out.txt 2>&1; echo "$2 rc $?"
{ grep -a -i "crash\|DROPPED\|shader:\|exception" oot.log; grep -a "TEST:" out.txt; } | tail -"${T:-6}"
