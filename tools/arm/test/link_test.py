#!/usr/bin/env python3
"""link_test.py OUT -- the console program with an off-screen Mesa context instead of SDL's video half (testsdl.c, testgame.c), from the objects
build_arm.py made, for qemu-arm. The EGL headers come from KHR (an SDL source's src/video/khronos)."""
import os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, os.path.dirname(HERE))
import build_arm as A
B = A.B
out = os.path.abspath(sys.argv[1]); W = os.path.join(A.OUT, "test"); os.makedirs(W, exist_ok=True)
A.SDL = SDL = os.environ.get("OOT_SDL", "/root/arm/sdl")
gs = {g["name"]: g for g in A.groups()}
def cc(path, g, inc=[]):
    o = os.path.join(W, os.path.basename(path) + ".o"); src = os.path.join(HERE, path)
    if os.path.isfile(o) and os.path.getmtime(o) > os.path.getmtime(src): return o
    cmd = A.compile_cmd(gs[g], src, o); i = cmd.index("-x"); r = subprocess.run(cmd[:i] + inc + ["-w"] + cmd[i:], capture_output=True, text=True)
    if r.returncode: sys.exit(r.stderr[-3000:])
    return o
src = open(os.path.join(HERE, "testsdl.c")).read()
sdl = sum([["--redefine-sym", "SDL_%s=TS_%s" % (n, n)] for n in sorted(set(re.findall(r"\bTS_(\w+)\(", src)))], [])
objs = [cc("testsdl.c", "arm", ["-I", os.environ.get("KHR", SDL)]), cc("testgame.c", "game"), cc("testname.cpp", "lus")]
for o in open(os.path.join(A.OUT, "link", "objs.txt")).read().split("\n"):
    red = []
    if "/obj/arm/" in o and re.search(r"/arm_\w+\.", o): red = list(sdl)
    if o.endswith("/code/graph.obj"): red = ["--redefine-sym", "Graph_ProcessGfxCommands=T_process"]
    if red:
        n = os.path.join(W, os.path.basename(o))
        if not os.path.isfile(n) or os.path.getmtime(n) < os.path.getmtime(o): subprocess.check_call(["arm-linux-gnueabihf-objcopy"] + red + [o, n])
        o = n
    objs.append(o)
shim = os.path.join(W, "gl_shim.o"); subprocess.check_call(["arm-linux-gnueabihf-objcopy"] + sdl + [os.path.join(A.OUT, "link", "gl_shim.o"), shim])
libs = [os.path.join(A.OUT, "lib", n + ".a") for n in ("deps", "imgui", "lus")]
r = subprocess.run(A.ZIG + ["c++"] + A.TARGET + ["-o", out] + objs + [shim, "-Wl,--start-group"] + libs + ["-Wl,--end-group", os.path.join(SDL, "libSDL2.a"),
    "-Wl,--image-base=0x20000000", "-Wl,--gc-sections", "-L" + os.path.join(A.OUT, "link"), "-Wl,--no-as-needed", "-l:libmali.so.1", "-lm", "-lpthread", "-ldl", "-lrt"], capture_output=True, text=True)
if r.returncode: print(r.stderr[-4000:]); sys.exit(1)
print("linked", out)
