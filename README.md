# Lethal Alliance PC Port

An unofficial, work-in-progress native Windows port of **Star Wars: Lethal Alliance** for the PSP, made by static recompilation.

**No game files are included, and none will ever be provided. Bring your own copy.**

## How it works

`psp2c.py` reads the game's own program, `PSP_GAME/USRDIR/SYSTEM/STARWARS_PSP.PRX`, straight out of **your** ISO and translates its MIPS (Allegrex) code into C, one C function per game function. The `runtime/` folder is the C code that stands in for the PSP: its system calls (threads, files, memory), the screen, the controls, the sound, the movies and the GE graphics chip. The Zig C compiler then builds that into a Windows program on your PC.

The game's files are read straight from the ISO while it plays, so nothing has to be extracted.

When the game reaches code that wasn't translated yet, the program saves the address (`native_learned.txt`) and closes. The launcher translates that too, builds again and starts the game again. So the port keeps learning the game's code as it is played.

## What you need

- Your own dump of the game as an ISO (ULES00599, Europe).
- Python 3.12 or newer.
- Zig, for the C compiler: `winget install zig.zig`
- A PC with an x86-64-v3 processor (AVX2 and FMA).

## Building and playing

Put this folder, as `LethalAlliancePC_update`, next to your ISO. Then run:

```
python LethalAlliancePC_update\launcher.py
```

The launcher builds the game and starts it, and builds again by itself whenever the game learns new code. `--build` only builds, and `--clean` builds everything again from scratch.

`menu.c` is a start menu laid out like the Battlefront III PC launcher (LAUNCH, settings, controls, controller support), with settings (picture size and shape, smooth textures, full screen, language) that starts the launcher. Its first lines show how to build it.

## Features

- Keyboard, and Xbox-style controllers (XInput).
- Sharper picture: up to 4 times the PSP's resolution, 16:9 widescreen, smooth textures, full screen. HD textures from a `textures` folder (make a pack from your own copy with `tools/upscale_textures.py`). Drawn with Direct3D 11 on the processor (WARP).
- The game's movies with their sound.
- F12 saves a bug report (a screenshot, every picture buffer and the list of what was drawn) into `bug_reports`.

## Credits

- The start menu's layout (side bar, LAUNCH button, controller hints) and the release layout (one exe to download, README.txt, CHANGELOG.txt and VERSION.txt beside it) and the 0.x.y version
  numbers follow **xbenjames**' Star Wars Battlefront III PC port: https://github.com/xbenjames/SWBF3-PC
  No code from it is used here.
- The PPSSPP emulator project: the documentation of the PSP hardware and its system calls.
- Zig (the C compiler that builds the game on your PC) and PyInstaller (which packs the launcher into an exe).

## Legal

This is an unofficial fan project. It is not affiliated with, endorsed by or sponsored by Lucasfilm, LucasArts, Disney, Sony or any other rights holder. Star Wars and all related names and marks belong to their owners. PSP is a trademark of Sony Interactive Entertainment.

This repository holds only original source code: the translator, the runtime, the launcher and the start menu. It contains no game code, no game data and no assets from the game, and it gives no way to get them. To use it, you must own the game and dump it from your own UMD yourself. Do not ask for game files, and do not share them in this repository's issues or pull requests.

The port is provided as it is, with no warranty of any kind.
