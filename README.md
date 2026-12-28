<p align="center"><img src="docs/banner.svg" alt="Lethal Alliance, from the PSP to Windows" width="100%"></p>

<p align="center">
  <a href="https://github.com/philippberk3l-ops/lethal-alliance-pc-port/releases/latest"><img src="https://img.shields.io/github/v/release/philippberk3l-ops/lethal-alliance-pc-port?label=latest%20version&color=2f81f7" alt="Latest version"></a>
  <a href="https://github.com/philippberk3l-ops/lethal-alliance-pc-port/releases"><img src="https://img.shields.io/github/downloads/philippberk3l-ops/lethal-alliance-pc-port/total?label=downloads&color=2ea043" alt="Total downloads"></a>
  <img src="https://img.shields.io/badge/Windows-64--bit-555" alt="For 64-bit Windows">
</p>

<p align="center">
  <b><a href="https://github.com/philippberk3l-ops/lethal-alliance-pc-port/releases/latest">Download</a></b> ·
  <a href="#play-in-three-steps">Install</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#something-not-working">Help</a> ·
  <a href="CHANGELOG.txt">What's new</a>
</p>

# Lethal Alliance PC Port

Play **Star Wars: Lethal Alliance** for the PSP as a native Windows program. It's a work in progress, but the levels are playable.

> [!IMPORTANT]
> **You need your own copy of the game.** No game files are included, and none will ever be provided.
>
> - **No game data is included.**
> - **Nothing is extracted.** The game's files and archives are read in place, straight from your ISO, which is never changed.

## Play in three steps

1. **Dump your own UMD** of the game to an `.iso` file.
2. **Put [LethalAlliancePC.exe and LethalAllianceMenu.exe](https://github.com/philippberk3l-ops/lethal-alliance-pc-port/releases/latest) in the folder with the ISO.**
3. **Double-click LethalAllianceMenu.exe and press LAUNCH.** To skip the menu, double-click LethalAlliancePC.exe.

The first start builds the game on your PC, which takes a few minutes. After that it starts in seconds. The game is read straight from your ISO, so there's nothing to extract.

| You need | |
|---|---|
| Game | The European PSP version (ULES00599) as an ISO |
| Processor | One with AVX2: Intel Core 4th generation (2013) or newer, AMD from 2015 on, every Ryzen |
| Anything else | No, the exe brings the rest |

## What you get

- **A sharper picture.** Up to 4 times the PSP's resolution, 16:9 widescreen, smooth textures and full screen.
- **Movies with sound.**
- **Keyboard or controller.** Xbox controllers work. PlayStation controllers are read directly too, but haven't been tested with this game yet.
- **A start menu** for the picture, language and controls.
- **HD textures**, if you like: [make a pack](#good-to-know) from your own copy and switch it on or off in the start menu.

## Controls

| PSP | Keyboard | Xbox | PlayStation |
|---|---|---|---|
| Move | WASD | Left stick | Left stick |
| D-pad | Arrow keys | D-pad | D-pad |
| Cross | K or Space | A | Cross |
| Circle | L | B | Circle |
| Square | J | X | Square |
| Triangle | I | Y | Triangle |
| L | Q | LB or LT | L1 or L2 |
| R | E | RB or RT | R1 or R2 |
| Start | Enter or Esc | Start | Options |
| Select | Backspace or Tab | Back | Create / Share |

**F11** or **Alt+Enter** switches full screen. **F12** saves a bug report.

## Something not working?

**The window closed and came back by itself.** That's normal. The game reached code that wasn't translated yet, so the port is building it in. Leave LethalAlliancePC.exe open and it starts the game again.

**Something looks wrong.** Press **F12** right there. It saves a screenshot and a list of what was drawn in `bug_reports`.

**It's slow.** The processor draws the picture, so choose a smaller picture size in the start menu. HD textures cost speed too.

**Windows warns about an unknown program.** The exe isn't signed. All of its code is in this repository, it never connects to the internet, and [SECURITY.md](SECURITY.md) shows how to check it.

Still stuck? [Open an issue](https://github.com/philippberk3l-ops/lethal-alliance-pc-port/issues) and add `native_log.txt` from the game's folder. Please never attach game files.

## Good to know

<details>
<summary><b>Make an HD texture pack</b></summary>

In PowerShell, in the game's folder, start the game so that it saves its textures into `textures_dump`:

```
$env:NATIVE_DUMP_TEX = "all"
.\LethalAlliancePC.exe
```

Play through the areas you want to cover. The exe doesn't bring the tool, so copy [`tools/upscale_textures.py`](tools/upscale_textures.py) from this repository into `LethalAlliancePC_update\tools`. Then make the pack (this needs Python):

```
python -m pip install Pillow numpy
python LethalAlliancePC_update\tools\upscale_textures.py --scale 2
```

It writes pictures of twice the size to `textures`, and the game uses them the next time it starts. `--scale 3` and `--scale 4` make bigger ones. Upscaling smooths the original art but doesn't add detail. You can also replace any BMP with your own picture: keep the filename.

The pack is made from your own ISO: keep it to yourself, and don't share it or add it to this repository.

</details>

<details>
<summary><b>How it works</b></summary>

This is a static recompilation, not an emulator. `psp2c.py` reads the game's own program, `PSP_GAME/USRDIR/SYSTEM/STARWARS_PSP.PRX`, straight out of **your** ISO and translates its MIPS (Allegrex) code into C, one C function per game function. The `runtime/` folder is the C code that stands in for the PSP: its system calls (threads, files, memory), the screen, the controls, the sound, the movies and the GE graphics chip. The Zig C compiler turns all of that into a Windows program on your PC.

The picture is drawn with Direct3D 11 on the processor (WARP), not on the graphics card.

When the game reaches code that wasn't translated yet, the program saves the address (`native_learned.txt`) and closes. The launcher translates that too, builds again and starts the game again. So the port keeps learning the game as you play it.

</details>

<details>
<summary><b>Build it from the source</b></summary>

You need Python 3.12 or newer and [Zig](https://ziglang.org) on the PATH.

Put this folder, as `LethalAlliancePC_update`, next to your ISO. Then run:

```
python LethalAlliancePC_update\launcher.py
```

It builds the game, starts it, and builds again whenever the game learns new code. `--build` only builds, and `--clean` builds everything again from scratch.

`menu.c` is the start menu; its first lines show how to build it. `make_release.py` builds the release files.

</details>

## More ports

- [The Force Unleashed II](https://github.com/philippberk3l-ops/tfu2-wii-pc-port) (Wii)
- [The Clone Wars - Lightsaber Duels](https://github.com/philippberk3l-ops/lightsaber-duels-pc-port) (Wii)
- [The Force Unleashed](https://github.com/philippberk3l-ops/force-unleashed-psp-pc-port) (PSP)

## Credits

- **[xbenjames](https://github.com/xbenjames/SWBF3-PC)**: the launcher's look, the release layout and the version numbers follow their Star Wars Battlefront III PC port. No code from it is used.
- **The PPSSPP emulator project**: the documentation of the PSP hardware and its system calls.
- **Zig** (the C compiler that builds the game on your PC; the release exe carries it, MIT licence) and **PyInstaller** (which packs the launcher into an exe).

## Legal

This is an unofficial fan project. It is not affiliated with, endorsed by or sponsored by Lucasfilm, LucasArts, Disney, Sony or any other rights holder. Star Wars and all related names and marks belong to their owners. PSP is a trademark of Sony Interactive Entertainment.

This repository holds only original source code: the translator, the runtime, the launcher and the start menu. It contains no game code, no game data and no assets from the game, and it gives no way to get them. To use it, you must own the game and dump it from your own UMD yourself. Do not ask for game files, and do not share them in this repository's issues or pull requests.

It's free, made by a fan for fun, and not meant to replace the original game or to harm anyone.

**For rights holders:** if Sony, Lucasfilm, Disney or any other rights holder has a problem with this project, please contact me first: [open an issue](https://github.com/philippberk3l-ops/lethal-alliance-pc-port/issues) and I'll answer. If you want it gone, I'll take it down myself.

The port is provided as it is, with no warranty of any kind.
