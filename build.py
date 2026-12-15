#!/usr/bin/env python3
"""
build.py - builds the Lethal Alliance PC port and, with --run, plays it.

Put this folder (LethalAlliancePC_update) next to your ISO, then:
    python LethalAlliancePC_update\\build.py           build LethalAllianceNative.exe
    python LethalAlliancePC_update\\build.py --run     build, play, and rebuild by itself
                                                       whenever the game finds new code
    python LethalAlliancePC_update\\build.py --clean   build everything again from scratch
"""
import argparse
import concurrent.futures as cf
import glob
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
GAME = os.path.dirname(HERE)
RUNTIME = os.path.join(HERE, "runtime")
RECOMP = os.path.join(GAME, "LethalAlliancePC_recomp")
BUILD = os.path.join(GAME, "LethalAlliancePC_build")
EXE = os.path.join(GAME, "LethalAllianceNative.exe")
LEARNED = os.path.join(GAME, "native_learned.txt")

CFLAGS = ["-target", "x86_64-windows-gnu", "-march=x86_64_v3", "-O2", "-fwrapv", "-fno-strict-aliasing",
          "-gline-tables-only", "-I", RUNTIME, "-Wno-everything"]
RUNTIME_FLAGS = CFLAGS[:-1] + ["-Wall", "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-but-set-variable",
                               "-Wno-missing-braces"]
LIBS = ["-lwinmm", "-lgdi32", "-luser32"]


def find_iso():
    isos = sorted(glob.glob(os.path.join(GAME, "*.iso")))
    if not isos:
        sys.exit(f"No ISO found in {GAME}. Put your dump of Star Wars: Lethal Alliance there.")
    return isos[0]


def translate(iso):
    sys.path.insert(0, HERE)
    import psp2c
    elf_iso = psp2c.Iso(iso)
    elf = psp2c.Elf(elf_iso.read(psp2c.GAME_ELF), psp2c.GAME_ELF)
    learned = psp2c.read_learned(LEARNED)
    if learned:
        print(f"using {len(learned)} code addresses learned while playing")
    psp2c.write_output(elf, iso, RECOMP, "g", learned=learned)


def needs(src, obj, extra=()):
    if not os.path.exists(obj):
        return True
    t = os.path.getmtime(obj)
    return any(os.path.getmtime(p) > t for p in (src, *extra))


def compile_one(src, obj, flags):
    r = subprocess.run(["zig", "cc", *flags, "-c", src, "-o", obj], capture_output=True, text=True)
    return src, r.returncode, (r.stdout + r.stderr).strip()


def build(clean=False):
    iso = find_iso()
    if clean:
        shutil.rmtree(BUILD, ignore_errors=True)
    os.makedirs(BUILD, exist_ok=True)
    t0 = time.time()
    translate(iso)
    headers = glob.glob(os.path.join(RUNTIME, "*.h"))
    jobs = []
    for src in sorted(glob.glob(os.path.join(RECOMP, "*.c"))):
        obj = os.path.join(BUILD, os.path.basename(src)[:-2] + ".o")
        if needs(src, obj, [os.path.join(RUNTIME, "runtime.h"), os.path.join(RECOMP, "funcs.h")]):
            jobs.append((src, obj, CFLAGS))
    for src in sorted(glob.glob(os.path.join(RUNTIME, "*.c"))):
        obj = os.path.join(BUILD, "rt_" + os.path.basename(src)[:-2] + ".o")
        if needs(src, obj, headers):
            jobs.append((src, obj, RUNTIME_FLAGS))
    print(f"compiling {len(jobs)} files on {os.cpu_count()} cores...")
    failed = False
    with cf.ThreadPoolExecutor(max_workers=os.cpu_count()) as ex:
        for src, rc, out in ex.map(lambda j: compile_one(*j), jobs):
            if out:
                print(f"--- {os.path.basename(src)}\n{out}")
            if rc:
                failed = True
    if failed:
        sys.exit("build failed")
    objs = sorted(glob.glob(os.path.join(BUILD, "*.o")))
    exe_tmp = EXE + ".new"
    r = subprocess.run(["zig", "cc", "-target", "x86_64-windows-gnu", *objs, *LIBS, "-o", exe_tmp], capture_output=True, text=True)
    if r.returncode:
        print(r.stdout + r.stderr)
        sys.exit("link failed")
    try:
        os.replace(exe_tmp, EXE)
    except PermissionError:
        sys.exit(f"{EXE} is in use: close the game and build again")
    for junk in (exe_tmp[:-4] + ".pdb.new", ):
        if os.path.exists(junk):
            os.remove(junk)
    print(f"built {EXE} in {time.time() - t0:.0f} s")


def run_loop():
    while True:
        r = subprocess.run([EXE], cwd=GAME)
        if r.returncode != 76:
            print(f"the game exited with code {r.returncode}")
            return r.returncode
        print("the game found new code: translating it and building again")
        build()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", action="store_true", help="play after building; rebuild when new code is found")
    ap.add_argument("--clean", action="store_true", help="rebuild everything")
    a = ap.parse_args()
    build(a.clean)
    if a.run:
        sys.exit(run_loop())


if __name__ == "__main__":
    main()
