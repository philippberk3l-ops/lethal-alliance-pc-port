"""Makes a release of the Lethal Alliance PC port, the same way every time, so anyone can rebuild it and compare.

  python LethalAlliancePC_update/make_release.py <out folder>

Needs PyInstaller (pip install pyinstaller) and Zig. Writes into <out folder>: LethalAlliancePC-Setup.exe (the installer), LethalAlliancePC.exe (the launcher,
with the translator, build script, runtime and VERSION.txt inside), LethalAllianceMenu.exe (the start menu), a zip
with both and the small text files, and SHA256SUMS.txt. No game file is ever put in: only the files named below.
"""
import glob
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
INSIDE = ["psp2c.py", "build.py", "VERSION.txt", "README.txt", "CHANGELOG.txt"]   # plus runtime/*
BESIDE = ["README.txt", "CHANGELOG.txt", "VERSION.txt"]


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def main(out):
    with open(os.path.join(HERE, "VERSION.txt"), encoding="ascii") as f:
        version = f.read().strip()
    os.makedirs(out, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        bundle = os.path.join(tmp, "bundle")
        os.makedirs(bundle)
        for rel in INSIDE:
            shutil.copyfile(os.path.join(HERE, rel), os.path.join(bundle, rel))
        # the whole runtime folder: .c .h .inc, and at3/ (the movie sound decoder with its licence)
        shutil.copytree(os.path.join(HERE, "runtime"), os.path.join(bundle, "runtime"),
                        ignore=shutil.ignore_patterns("__pycache__", "*.o"))
        subprocess.run([sys.executable, "-m", "PyInstaller", "--onefile", "--console", "--noconfirm", "--name", "LethalAlliancePC",
                        "--add-data", f"{bundle}{os.pathsep}bundle", "--distpath", out,
                        "--workpath", os.path.join(tmp, "work"), "--specpath", tmp, os.path.join(HERE, "launcher.py")], check=True)
    menu = os.path.join(out, "LethalAllianceMenu.exe")
    subprocess.run(["zig", "cc", "-target", "x86_64-windows-gnu", "-O2", "-municode", "-Wl,--subsystem,windows",
                    os.path.join(HERE, "menu.c"), "-lgdi32", "-luser32", "-lshell32", "-ladvapi32", "-o", menu], check=True)
    if os.path.isfile(menu[:-4] + ".pdb"):
        os.remove(menu[:-4] + ".pdb")
    # the installer: one window that sets everything up, carrying the launcher, the menu and the text files
    with tempfile.TemporaryDirectory() as tmp:
        pay = os.path.join(tmp, "payload")
        os.makedirs(pay)
        for name in ["LethalAlliancePC.exe", "LethalAllianceMenu.exe"]:
            shutil.copyfile(os.path.join(out, name), os.path.join(pay, name))
        for rel in BESIDE:
            shutil.copyfile(os.path.join(HERE, rel), os.path.join(pay, rel))
        subprocess.run([sys.executable, "-m", "PyInstaller", "--onefile", "--windowed", "--noconfirm",
                        "--name", "LethalAlliancePC-Setup", "--add-data", f"{pay}{os.pathsep}payload",
                        "--distpath", out, "--workpath", os.path.join(tmp, "work"), "--specpath", tmp,
                        os.path.join(HERE, "installer.py")], check=True)
    exes = ["LethalAlliancePC-Setup.exe", "LethalAlliancePC.exe", "LethalAllianceMenu.exe"]
    zip_name = f"Lethal-Alliance-PC-{version}.zip"
    with zipfile.ZipFile(os.path.join(out, zip_name), "w", zipfile.ZIP_DEFLATED) as z:
        for e in exes[1:]:                       # the zip: launcher and menu (the installer is its own download)
            z.write(os.path.join(out, e), e)
        for rel in BESIDE:
            z.write(os.path.join(HERE, rel), rel)
    with open(os.path.join(out, "SHA256SUMS.txt"), "w", encoding="ascii", newline="\n") as f:
        for name in exes + [zip_name]:
            f.write(f"{sha256(os.path.join(out, name))}  {name}\n")
    print(f"Release {version} in {out}: {', '.join(exes + [zip_name])}, SHA256SUMS.txt")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    main(sys.argv[1])
