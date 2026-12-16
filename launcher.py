"""LethalAlliancePC.exe - the launcher for the Lethal Alliance PC port.

Put it next to your own ISO of Star Wars: Lethal Alliance and double-click it. It builds the game from the
ISO the first time (that takes a few minutes), then starts it. When the game reaches code that wasn't
translated yet, it closes with code 76; the launcher builds that in and starts the game again by itself.

  --play     build if needed, then play (the default)
  --build    only build
  --clean    build everything again from scratch, then play
  Anything else is passed on to the game (for example --mute).
"""
import importlib.util
import os
import shutil
import sys
# build.py and psp2c.py are loaded from the update folder at run time, so the packed exe has to carry
# everything they import (and anything a newer translator may import):
import argparse, bisect, collections, concurrent.futures, glob, hashlib, json, re, struct, subprocess, time, zlib  # noqa: F401

PREFIX, EXE, NAME = "LethalAlliancePC", "LethalAllianceNative.exe", "Star Wars: Lethal Alliance"


def say(msg=""):
    print(msg, flush=True)


def here():
    return os.path.dirname(os.path.abspath(sys.executable if getattr(sys, "frozen", False) else __file__))


def bundled():
    """In the released exe: the folder with the files it carries (translator, runtime, VERSION.txt)."""
    d = os.path.join(getattr(sys, "_MEIPASS", ""), "bundle")
    return d if getattr(sys, "frozen", False) and os.path.isdir(d) else None


def version_of(path):
    try:
        with open(path, encoding="ascii") as f:
            return tuple(int(x) for x in f.read().strip().split("."))
    except (OSError, ValueError):
        return ()


def find_game():
    """The folder with the ISO: the launcher's own folder, or the one above it (when the launcher sits in
    LethalAlliancePC_update)."""
    for d in (here(), os.path.dirname(here())):
        if any(f.lower().endswith(".iso") for f in os.listdir(d)):
            return d
    sys.exit("No ISO found. Put LethalAlliancePC.exe in the folder with your own dump of the game (an .iso file).\n"
             f"Looked in: {here()}")


def unpack(game):
    """The released exe carries the translator and the runtime. It puts them in LethalAlliancePC_update the first
    time, and again when the exe is a newer version than the files there. A newer translator of your own stays."""
    src = bundled()
    if not src:
        return
    upd = os.path.join(game, PREFIX + "_update")
    have, new = version_of(os.path.join(upd, "VERSION.txt")), version_of(os.path.join(src, "VERSION.txt"))
    fresh = not os.path.isfile(os.path.join(upd, "build.py")) or (new and new > have)
    if not fresh:
        return
    for root, _, files in os.walk(src):
        for f in files:
            rel = os.path.relpath(os.path.join(root, f), src)
            dest = os.path.join(upd, rel)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            shutil.copyfile(os.path.join(root, f), dest)
    say(f"Version {'.'.join(map(str, new))}: translator and runtime put in {PREFIX}_update.\n")


def load_builder(game):
    path = os.path.join(game, PREFIX + "_update", "build.py")
    if not os.path.isfile(path):
        sys.exit(f"{PREFIX}_update\\build.py is missing. Download LethalAlliancePC.exe again, or put the "
                 f"{PREFIX}_update folder next to your ISO.")
    spec = importlib.util.spec_from_file_location("lethal_build", path)
    b = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(b)
    return b


def last_error(game):
    """The game's own words about why it stopped, from native_log.txt."""
    try:
        with open(os.path.join(game, "native_log.txt"), encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()[-400:]
    except OSError:
        return ""
    return next((l for l in reversed(lines) if l.startswith("FATAL")), "")


def main(argv):
    os.system("")                                  # colours on in the Windows console
    if os.name == "nt":
        os.system(f"title {PREFIX} launcher")
    try:
        game = find_game()
        say(f"{NAME} - native PC port  (folder {game})\n")
        unpack(game)
        b = load_builder(game)
        game_args = [a for a in argv if a not in ("--play", "--build", "--clean")]
        ok = b.build(clean="--clean" in argv)
        if "--build" in argv:
            return 0 if ok else 1
        if not ok:
            if not os.path.isfile(b.EXE):
                return 1
            say("Playing the last working version.")
        say(f"\n=== {NAME} ===")
        code = b.run_loop(game_args)
        if code in (0, 0xC000013A):
            return 0
        why = last_error(game)
        say(f"\nThe game stopped (code {code:08X}). " + (why if why else "What happened is in native_log.txt."))
        return 1
    except SystemExit as e:
        say(str(e))
        return 1
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    code = main(sys.argv[1:])
    if code and not sys.argv[1:]:
        input("\nPress Enter to close...")
    sys.exit(code)
