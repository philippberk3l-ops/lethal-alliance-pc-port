# Lethal Alliance PC Port

An unofficial, work-in-progress native Windows port of **Star Wars: Lethal Alliance** for the PSP, made by static recompilation. It follows the same approach as the Lightsaber Duels PC port.

**No game files are included, and none will ever be provided. Bring your own copy.**

## How it works

`psp2c.py` reads the game's own program, `PSP_GAME/USRDIR/SYSTEM/STARWARS_PSP.PRX`, straight out of **your** ISO and translates its MIPS (Allegrex) code into C, one C function per game function. The `runtime/` folder is the C code that stands in for the PSP: its system calls (threads, files, memory), the screen, the controls, the sound and the GE graphics chip. The Zig C compiler builds all of it into a Windows program.

The game's files are read straight from the ISO while it plays, so nothing has to be extracted.

## What you need

- Your own dump of the game as an ISO (ULES00599, Europe).
- Python 3.12 or newer.
- Zig, for the C compiler: `winget install zig.zig`
- A PC with an x86-64-v3 processor (AVX2 and FMA).

## Building

Put this folder next to your ISO, then run:

```
python LethalAlliancePC_update\build.py
```

## Launcher and start menu

Like the other ports, there are two programs for players:

- `LethalAlliancePC.exe` (`launcher.py`, packed with PyInstaller): put it next to the ISO and double-click it. It builds the game the first time, then starts it. When the game reaches code that wasn't translated yet, it closes with code 76; the launcher builds that code in and starts the game again by itself.
- `LethalAllianceMenu.exe` (`menu.c`): the start menu, with picture size, shape, textures, screen and language, the controls, and a rebuild button.

`python LethalAlliancePC_update/make_release.py <out folder>` makes both, plus a zip and SHA256SUMS.txt.

## Legal

This is an unofficial fan project. It is not affiliated with, endorsed by or sponsored by Lucasfilm, LucasArts, Disney, Sony or any other rights holder. Star Wars and all related names and marks belong to their owners. PSP is a trademark of Sony Interactive Entertainment.

This repository holds only original source code: the translator, the runtime and the build script. It contains no game code, no game data and no assets from the game, and it gives no way to get them. To use it, you must own the game and dump it from your own UMD yourself. Do not ask for game files, and do not share them in this repository's issues or pull requests.

The port is provided as it is, with no warranty of any kind.
