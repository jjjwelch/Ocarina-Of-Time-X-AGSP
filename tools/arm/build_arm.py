#!/usr/bin/env python3
"""Ocarina of Time for the AGSP console (32-bit ARM Linux, Mali GLES2, SDL2 KMSDRM): Ship of Harkinian's game code and libultraship's
resources from the Xbox build's file lists (tools/build.py), compiled with zig for arm-linux-gnueabihf (glibc 2.29); the drawing, the sound,
the pads and the rest of the console's own are in arm/.

    python3 tools/arm/build_arm.py [-k] [-j N] [--only GROUP[,GROUP]] [--file REGEX] [--no-link] --sdl DIR
"""
import argparse, glob, os, re, subprocess, sys
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import build as B   # the Xbox's build script: sources, defines and include lists

ROOT = B.ROOT
ARM = os.path.join(ROOT, "arm")
OUT = os.path.join(ROOT, "build-arm")
B.BUILD = OUT
B.LTO = False
SDL = os.environ.get("OOT_SDL", "")
ZIG = [sys.executable, "-m", "ziglang"]
TARGET = ["-target", "arm-linux-gnueabihf.2.29", "-mcpu=cortex_a7", "-mfloat-abi=hard", "-mfpu=neon-vfpv4"]

def flags(lang):
    f = TARGET + ["-O2", "-fno-math-errno", "-fno-stack-protector", "-fms-extensions", "-ffunction-sections", "-fdata-sections", "-fsigned-char",
                  "-fno-sanitize=undefined", "-g1", "-D__ASSERT_VERBOSE", "-U_DEBUG", "-DLUS_ARM", "-D_FILE_OFFSET_BITS=64",
                  "-Wno-c++11-narrowing", "-Wno-address-of-temporary", "-Wno-multichar", "-Wno-unused-command-line-argument",
                  "-Wno-deprecated-enum-enum-conversion", "-Wno-pragma-pack", "-include", os.path.join(ARM, "include", "arm_prelude.h")]
    if lang == "c++":
        f += ["-std=c++20", "-fexceptions", "-frtti", "-D_GNU_SOURCE", "-D_LIBCPP_ENABLE_CXX17_REMOVED_AUTO_PTR"]
    else:
        f += ["-std=gnu11"]
    return f

def extra_of(g):
    return [d for d in g["extra"] if d not in ("-ffreestanding", "-fno-builtin", "-mno-ms-bitfields")]

def includes(g):
    out = []
    for inc in [os.path.join(ARM, "include"), SDL, os.path.join(SDL, "include")] + g["incs"]:
        if inc != os.path.join(B.XBOX, "include"): out += ["-I", inc]
    # what is left of the Xbox's own headers (imgui's types, the log's names), after everything else
    return out + ["-I", os.path.join(B.XBOX, "include")]

def compile_cmd(g, src, obj, pch=None):
    lang = B.lang_of(src)
    hot = any(re.search(h, B.rel(src)) for h in g.get("hot", []))
    cmd = ZIG + ["c++" if lang == "c++" else "cc"] + flags(lang) + extra_of(g) + [d for d in g["defs"] if d != "-DNOMINMAX"] + includes(g)
    if pch: cmd += ["-include", pch[:-len(".pch")]] if hot else ["-include-pch", pch]
    if hot: cmd += [g.get("hot_opt", "-O2")]
    return cmd + ["-x", lang, "-c", src, "-o", obj, "-MD", "-MF", obj + ".d"]
B.compile_cmd = compile_cmd
B.obj_path = lambda group, src: os.path.join(OUT, "obj", group, os.path.splitext(os.path.relpath(src, ROOT))[0].replace("..", "_") + ".obj")

def build_pch(g, lang):
    """the headers nearly every file of a group reads, once"""
    headers = g.get("pch")
    if not headers: return None
    hdr = os.path.join(OUT, "pch", "%s_%s.h" % (g["name"], lang.replace("+", "x")))
    B.write_if_changed(hdr, "".join('#include "%s"\n' % h if os.path.isabs(h) else "#include <%s>\n" % h for h in headers))
    out = hdr + ".pch"
    cmd = ZIG + ["c++" if lang == "c++" else "cc"] + flags(lang) + extra_of(g) + [d for d in g["defs"] if d != "-DNOMINMAX"] + includes(g) + \
          ["-x", lang + "-header", hdr, "-o", out, "-MD", "-MF", out + ".d"]
    text = "\n".join(cmd)
    if B.deps_newer_pch(out, text):
        rc, msg = B.run(cmd, os.path.join(OUT, "log", g["name"], "pch_%s.log" % lang))
        if rc != 0:
            print("build: %s's %s precompiled header failed:\n%s" % (g["name"], lang, B.first_errors(msg, 12)))
            return False
        open(out + ".cmd", "w").write(text)
    return out
B.build_pch = build_pch

# libultraship: its display list interpreter, renderers and window are arm/'s
B.LUS_EXCLUDE += [r"/fast/backends/", r"/fast/interpreter\.cpp$", r"/fast/Fast3dWindow\.cpp$", r"/fast/debug/", r"/audio/XboxAudioPlayer\.cpp$"]

def groups():
    gs = []
    for g in B.groups():
        if g["name"] == "xbox":
            g = dict(g, name="arm", srcs=sorted(glob.glob(os.path.join(ARM, "src", "**", "*.c*"), recursive=True)) + [s for s in g["srcs"] if s.endswith("lusx_zip.c")],
                     incs=[os.path.join(ARM, "src")] + g["incs"], hot=[r"arm/src/"], hot_opt="-O3")
        gs.append(g)
    return gs

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-k", action="store_true"); ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--only"); ap.add_argument("--file"); ap.add_argument("--no-link", action="store_true")
    ap.add_argument("--sdl")
    a = ap.parse_args()
    global SDL
    if a.sdl: SDL = a.sdl
    if not SDL: sys.exit("build: --sdl DIR: where the static SDL2 is (tools/arm/build_sdl.sh)")
    B.generate()
    for inc in ("lus", "soh"):   # the Xbox's test tools (overlay, black box): not on the console
        B.write_if_changed(os.path.join(B.GEN, inc, "lusx_debug_config.h"), "#define LUSX_DEBUG_TOOLS 0\n")
    only = a.only.split(",") if a.only else None
    objs, libs, failed = [], [], []
    for g in groups():
        if only and g["name"] not in only: continue
        o, f = B.compile_group(g, a.j, a.k, a.file, None)
        if g["name"] in ("deps", "imgui", "lus") and not f:
            # as on the PC: libraries, an object is linked only when something needs it
            lib = os.path.join(OUT, "lib", g["name"] + ".a")
            os.makedirs(os.path.dirname(lib), exist_ok=True)
            if not a.file and (not os.path.isfile(lib) or any(os.path.getmtime(x) > os.path.getmtime(lib) for x in o)):
                if os.path.isfile(lib): os.remove(lib)
                rsp = lib + ".rsp"
                open(rsp, "w").write("\n".join(o) + "\n")
                subprocess.check_call(ZIG + ["ar", "rcs", lib, "@" + rsp])
            libs.append(lib)
        else:
            objs += o
        failed += f
        if f and not a.k: break
    if failed:
        print("build: %d files failed (logs in build-arm/log)" % len(failed)); sys.exit(1)
    if not (a.no_link or only or a.file):
        subprocess.check_call([sys.executable, os.path.join(HERE, "link_arm.py"), os.path.join(OUT, "oot.arm"), SDL] + objs + ["--libs"] + libs)

if __name__ == "__main__":
    main()
