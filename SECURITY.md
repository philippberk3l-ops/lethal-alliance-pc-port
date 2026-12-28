# Security and transparency

Everything in the releases is built from the code in this repository, and you can check that yourself.

## What the programs do

- **The launcher** (`LethalAlliancePC.exe`, built from `launcher.py`) reads your own ISO, runs the translator
  (`psp2c.py`) on it, compiles the result with the Zig compiler, and starts the game it built.
  It writes only into the game's folder (`LethalAlliancePC_update`, `LethalAlliancePC_recomp`,
  `LethalAlliancePC_build`, `LethalAllianceNative.exe`, `native_*.txt`).
- **The game** (`LethalAllianceNative.exe`, built on your PC) reads the game files from the ISO, and writes its saves, settings and reports
  into the same folder. When it learns new code, it starts the launcher next to it.
- **The C compiler:** `LethalAlliancePC.exe` carries the official Zig compiler (without its manual, otherwise unchanged), which the launcher
  unpacks once into `LethalAlliancePC_update\zig`. Its licence is in `ZIG_LICENSE.txt`.

## What they never do

- No extracting: the game's files and archives are read in place from your ISO, and no unpacked copies of them are saved.
  Apart from your saves, settings and reports, only the game's program, translated and built on your PC, lands on
  your disk. Textures are saved only if you switch
  that on yourself, to make an HD pack.
- No network: nothing connects to the internet, nothing is downloaded, no data is sent anywhere. (You can check:
  there's no socket, HTTP or download call in `psp2c.py`, `launcher.py`, `build.py`, `menu.c` or `runtime/`.) The game's
  ad-hoc network play is answered with "no network".
- No changes to Windows: no registry writes (the start menu only reads the processor's name), no services, no start-up entries, no administrator rights needed.
- The ISO itself is never changed.
- The only programs started are Zig (to compile), the game it built, and the launcher. The start menu also opens
  the game's folder or the log in Explorer or Notepad when you press those buttons.

## Checking a release

- Every release lists the SHA-256 checksum of each file. In PowerShell: `Get-FileHash LethalAlliancePC.exe`
- The exe is the Python launcher packed with PyInstaller, with `psp2c.py` and the runtime inside it, and `LethalAllianceMenu.exe` is `menu.c`
  built with Zig. You can rebuild both from this repository with `make_release.py` and compare, or skip the exes and
  run `python launcher.py` directly.
- The release exes aren't signed with a certificate, so Windows SmartScreen or an antivirus may warn about an unknown
  program. That is common for PyInstaller programs. If you'd rather not run it, use the Python script instead.

## Reporting a problem

If you find a security problem, please open an issue on this repository (without game files), or a private security
advisory under the repository's Security tab.
