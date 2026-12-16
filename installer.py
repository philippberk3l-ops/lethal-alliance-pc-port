"""LethalAlliancePC-Setup.exe - installer for the Lethal Alliance PC port.

One window: pick a folder, point it at your own ISO, and it sets everything up:
  - puts the launcher (LethalAlliancePC.exe) and the start menu (LethalAllianceMenu.exe) in the folder,
  - links your ISO into it (no extra disk space; copied only when it is on another drive),
  - installs the free Zig C compiler with winget if it is missing (only when that box is ticked),
  - builds the game once, so the first start is quick,
  - makes desktop and Start menu shortcuts and an entry under Settings > Apps to uninstall.
No game file is in this installer: it only uses the ISO you point it at.

Run as "Uninstall.exe" (the copy it leaves in the game folder) or with --uninstall to remove it again.
Your saves and your ISO are kept unless you tick the boxes to remove them too.

Unattended (tests):  --yes --dir <folder> --iso <file> [--no-shortcuts] [--no-build] [--no-zig] [--no-register]
"""
import os
import shutil
import struct
import subprocess
import sys
import threading

NAME = "Star Wars: Lethal Alliance - PC"
KEY = r"Software\Microsoft\Windows\CurrentVersion\Uninstall\LethalAlliancePC"
GAME_ID = b"ULES00599"
PROGRAM = ["LethalAlliancePC.exe", "LethalAllianceMenu.exe", "README.txt", "CHANGELOG.txt", "VERSION.txt"]
MADE = ["LethalAlliancePC_update", "LethalAlliancePC_build", "LethalAlliancePC_recomp", "bug_reports",
        "LethalAllianceNative.exe", "LethalAllianceNative.pdb", "native_log.txt", "native_learned.txt",
        "native_settings.txt", "native_crash_vram.bin", "native_shot.bmp", "Uninstall.exe"]
SAVES = "LethalAlliancePC_saves"
NO_WINDOW = 0x08000000


def payload():
    """The files this installer carries (the launcher, the menu, the text files)."""
    base = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    return os.path.join(base, "payload")


def version():
    try:
        with open(os.path.join(payload(), "VERSION.txt"), encoding="ascii") as f:
            return f.read().strip()
    except OSError:
        return "?"


# ------------------------------------------------------------------ finding the ISO

def iso_game_id(path):
    """The game ID in an ISO's UMD_DATA.BIN (b"ULES00599"), or None when it is not a PSP game ISO."""
    try:
        with open(path, "rb") as f:
            f.seek(16 * 2048)
            pvd = f.read(2048)
            if pvd[1:6] != b"CD001":
                return None
            lba, size = struct.unpack_from("<I", pvd, 158)[0], struct.unpack_from("<I", pvd, 166)[0]
            f.seek(lba * 2048)
            root = f.read(min(size, 1 << 16))
            i = 0
            while i < len(root):
                n = root[i]
                if n == 0:
                    i = (i // 2048 + 1) * 2048
                    continue
                name = root[i + 33:i + 33 + root[i + 32]].split(b";")[0].upper()
                if name == b"UMD_DATA.BIN":
                    f.seek(struct.unpack_from("<I", root, i + 2)[0] * 2048)
                    return f.read(16).split(b"|")[0].replace(b"-", b"")   # stored as ULES-00599
                i += n
    except (OSError, struct.error):
        return None
    return None


def find_isos():
    """ISOs of this game in the usual places (two folders deep)."""
    home = os.path.expanduser("~")
    found = []
    for top in ("Downloads", "Desktop", "Documents", "Games", ""):
        start = os.path.join(home, top)
        if not os.path.isdir(start):
            continue
        for dirpath, dirs, files in os.walk(start):
            depth = dirpath[len(start):].count(os.sep)
            if depth >= 2 or (top == "" and depth >= 0 and dirpath != start):
                dirs[:] = []
            dirs[:] = [d for d in dirs if not d.startswith((".", "AppData"))]
            for fn in files:
                if fn.lower().endswith(".iso"):
                    p = os.path.join(dirpath, fn)
                    if p not in found and iso_game_id(p) == GAME_ID:
                        found.append(p)
    return found


# ------------------------------------------------------------------ installing

def find_zig():
    if shutil.which("zig"):
        return True
    links = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WinGet")
    for dirpath, _, files in os.walk(links):
        if "zig.exe" in files:
            return True
    return False


def place_iso(iso, folder, say):
    """Hard link when both are on one drive (no extra space), otherwise a copy."""
    dest = os.path.join(folder, os.path.basename(iso))
    if os.path.exists(dest):
        if os.path.samefile(dest, iso) or os.path.getsize(dest) == os.path.getsize(iso):
            say("ISO is already in the folder.")
            return dest
    try:
        os.link(iso, dest)
        say("ISO linked into the folder (no extra disk space).")
        return dest
    except OSError:
        pass
    say("ISO is on another drive: copying it (about 900 MB)...")
    total, done = os.path.getsize(iso), 0
    with open(iso, "rb") as src, open(dest + ".part", "wb") as out:
        while True:
            block = src.read(8 << 20)
            if not block:
                break
            out.write(block)
            done += len(block)
            say(None, done / total)
    os.replace(dest + ".part", dest)
    say("ISO copied.")
    return dest


def shortcut(path, target, folder, desc):
    ps = ("$s=(New-Object -ComObject WScript.Shell).CreateShortcut($env:LNK);$s.TargetPath=$env:TGT;"
          "$s.WorkingDirectory=$env:DIR;$s.Description=$env:DSC;$s.IconLocation=$env:TGT+',0';$s.Save()")
    env = dict(os.environ, LNK=path, TGT=target, DIR=folder, DSC=desc)
    subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", ps], env=env,
                   creationflags=NO_WINDOW, check=False)


def shortcut_paths():
    desktop = os.path.join(os.path.expanduser("~"), "Desktop", "Lethal Alliance PC.lnk")
    menu = os.path.join(os.environ.get("APPDATA", ""), "Microsoft", "Windows", "Start Menu", "Programs",
                        "Lethal Alliance PC.lnk")
    return desktop, menu


def register(folder):
    import winreg
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, KEY) as k:
        for name, value in (("DisplayName", "Star Wars: Lethal Alliance - PC (fan port)"),
                            ("DisplayVersion", version()),
                            ("Publisher", "Lethal Alliance PC port"),
                            ("InstallLocation", folder),
                            ("DisplayIcon", os.path.join(folder, "LethalAllianceMenu.exe")),
                            ("UninstallString", '"' + os.path.join(folder, "Uninstall.exe") + '"')):
            winreg.SetValueEx(k, name, 0, winreg.REG_SZ, value)
        winreg.SetValueEx(k, "NoModify", 0, winreg.REG_DWORD, 1)
        winreg.SetValueEx(k, "NoRepair", 0, winreg.REG_DWORD, 1)


def install(folder, iso, zig, build, shortcuts, say):
    """Does the whole install. say(text, fraction) reports progress; returns True when it worked."""
    os.makedirs(folder, exist_ok=True)
    for f in PROGRAM:
        shutil.copyfile(os.path.join(payload(), f), os.path.join(folder, f))
    if getattr(sys, "frozen", False):
        shutil.copyfile(sys.executable, os.path.join(folder, "Uninstall.exe"))
    say(f"Program files put in {folder}.")
    place_iso(iso, folder, say)
    if not find_zig():
        if not zig:
            say("The Zig C compiler is missing; the game is built the first time you start it, after you\n"
                "install Zig (winget install zig.zig).")
            build = False
        else:
            say("Installing the Zig C compiler with winget (free, from ziglang.org)...")
            r = subprocess.run(["winget", "install", "-e", "--id", "zig.zig", "--silent",
                                "--accept-source-agreements", "--accept-package-agreements"],
                               creationflags=NO_WINDOW, capture_output=True, text=True)
            if not find_zig():
                say("Zig could not be installed (winget said: "
                    + (r.stdout + r.stderr).strip().splitlines()[-1:][0] if (r.stdout + r.stderr).strip() else "nothing")
                say("Install it by hand with:  winget install zig.zig   - the game builds when you first start it.")
                build = False
            else:
                say("Zig installed.")
    if shortcuts:
        desktop, menu = shortcut_paths()
        target = os.path.join(folder, "LethalAllianceMenu.exe")
        shortcut(desktop, target, folder, NAME)
        shortcut(menu, target, folder, NAME)
        say("Shortcuts made on the desktop and in the Start menu.")
    if "--no-register" not in sys.argv:
        try:
            register(folder)
        except OSError:
            pass
    if build:
        say("Building the game from your ISO (a few minutes, only this once)...")
        p = subprocess.Popen([os.path.join(folder, "LethalAlliancePC.exe"), "--build"], cwd=folder,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=NO_WINDOW)
        buf, last = b"", ""
        while True:
            ch = p.stdout.read(1)
            if not ch:
                break
            if ch in b"\r\n":
                line = buf.decode("utf-8", "replace").strip()
                buf = b""
                if "%" in line and "[" in line:              # the build's own progress bar
                    try:
                        say(None, int(line.split("%")[0].split()[-1]) / 100.0)
                    except ValueError:
                        pass
                elif line and line != last:
                    say(line)
                    last = line
            else:
                buf += ch
        if p.wait() != 0:
            say("The build did not finish. Start the game from the menu; it tries again and says what is wrong.")
            return False
        say("Game built.")
    say("Done. Start it with the Lethal Alliance PC shortcut (or LethalAllianceMenu.exe in the folder).", 1.0)
    return True


def remove(path):
    """Deletes a file or folder; retries for a while, since a game that is just closing may still hold it."""
    import time
    for _ in range(20):
        try:
            if os.path.isdir(path):
                shutil.rmtree(path)
            elif os.path.exists(path):
                os.remove(path)
            return True
        except OSError:
            time.sleep(0.5)
    return False


def uninstall(folder, remove_saves, remove_iso, say):
    for p in shortcut_paths():
        if os.path.isfile(p):
            os.remove(p)
    for name in PROGRAM + MADE + ([SAVES] if remove_saves else []):
        p = os.path.join(folder, name)
        if name == "Uninstall.exe":
            continue
        if not remove(p):
            say(f"Could not remove {p} (is the game still running?)")
    for fn in os.listdir(folder):
        if fn.startswith("native_") or (remove_iso and fn.lower().endswith(".iso")):
            if not remove(os.path.join(folder, fn)):
                say(f"Could not remove {fn} (is the game still running?)")
    try:
        import winreg
        winreg.DeleteKey(winreg.HKEY_CURRENT_USER, KEY)
    except OSError:
        pass
    # the running Uninstall.exe and the folder (when empty) go once this program has closed
    me = os.path.join(folder, "Uninstall.exe")
    subprocess.Popen(f'cmd /c ping -n 3 127.0.0.1 >nul & del /f /q "{me}" & rmdir "{folder}"',
                     creationflags=NO_WINDOW)
    kept = not remove_saves and os.path.isdir(os.path.join(folder, SAVES))
    say("Removed." + (f" Your saves stay in {os.path.join(folder, SAVES)}." if kept else "")
        + ("" if remove_iso else " Your ISO stays too."), 1.0)


# ------------------------------------------------------------------ the window

BG, PANEL, FG, DIM, ACCENT = "#0b0d10", "#15191f", "#e8e8e8", "#8a93a0", "#f0b429"


def gui(uninstalling):
    import tkinter as tk
    from tkinter import filedialog, ttk

    root = tk.Tk()
    root.title(("Uninstall " if uninstalling else "Install ") + NAME)
    root.configure(bg=BG)
    root.geometry("720x560")
    root.minsize(640, 520)
    style = ttk.Style(root)
    style.theme_use("clam")
    style.configure("TProgressbar", troughcolor=PANEL, background=ACCENT, bordercolor=PANEL, lightcolor=ACCENT,
                    darkcolor=ACCENT)
    font = ("Segoe UI", 10)

    tk.Label(root, text="STAR WARS", bg=BG, fg=ACCENT, font=("Segoe UI", 11, "bold")).pack(anchor="w", padx=28, pady=(22, 0))
    tk.Label(root, text="LETHAL ALLIANCE  PC", bg=BG, fg=FG, font=("Segoe UI", 24, "bold")).pack(anchor="w", padx=26)
    tk.Label(root, text=("Uninstall" if uninstalling else "Installer") + f"  -  version {version()}  -  "
             "unofficial fan port, no game files included", bg=BG, fg=DIM, font=font).pack(anchor="w", padx=28, pady=(0, 14))

    body = tk.Frame(root, bg=PANEL)
    body.pack(fill="x", padx=26)
    here = os.path.dirname(sys.executable) if getattr(sys, "frozen", False) else os.getcwd()
    folder = tk.StringVar(value=here if uninstalling else
                          os.path.join(os.path.expanduser("~"), "Games", "Lethal Alliance PC"))
    iso = tk.StringVar()
    opt = {k: tk.BooleanVar(value=v) for k, v in (("zig", True), ("build", True), ("shortcuts", True),
                                                   ("saves", False), ("iso", False))}

    def row(label, var, browse):
        f = tk.Frame(body, bg=PANEL)
        f.pack(fill="x", padx=16, pady=(12, 0))
        tk.Label(f, text=label, bg=PANEL, fg=DIM, font=font, width=12, anchor="w").pack(side="left")
        tk.Entry(f, textvariable=var, bg=BG, fg=FG, insertbackground=FG, relief="flat", font=font).pack(
            side="left", fill="x", expand=True, ipady=4)
        tk.Button(f, text="Browse...", command=browse, bg=BG, fg=FG, activebackground=ACCENT, relief="flat",
                  font=font, padx=10).pack(side="left", padx=(8, 0))

    def check(text, var):
        tk.Checkbutton(body, text=text, variable=var, bg=PANEL, fg=FG, selectcolor=BG, activebackground=PANEL,
                       activeforeground=FG, font=font, anchor="w").pack(fill="x", padx=16, pady=(6, 0))

    if not uninstalling:
        row("Install to", folder, lambda: folder.set(filedialog.askdirectory(initialdir=folder.get()) or folder.get()))
        row("Your ISO", iso, lambda: iso.set(filedialog.askopenfilename(
            title="Your Star Wars: Lethal Alliance ISO (ULES00599)", filetypes=[("PSP disc image", "*.iso")]) or iso.get()))
        if not find_zig():
            check("Install the free Zig C compiler with winget (needed to build the game; agrees to its terms)", opt["zig"])
        check("Build the game now, so the first start is quick (a few minutes)", opt["build"])
        check("Shortcuts on the desktop and in the Start menu", opt["shortcuts"])
    else:
        tk.Label(body, text=f"Folder: {folder.get()}", bg=PANEL, fg=FG, font=font, anchor="w").pack(fill="x", padx=16, pady=(12, 0))
        check("Also delete my saves (LethalAlliancePC_saves)", opt["saves"])
        check("Also delete the ISO in this folder (only the link or copy here, not the original)", opt["iso"])
    tk.Frame(body, bg=PANEL, height=14).pack()

    log = tk.Text(root, height=8, bg=BG, fg=DIM, relief="flat", font=("Consolas", 9), wrap="word")
    log.pack(fill="both", expand=True, padx=26, pady=(14, 6))
    bar = ttk.Progressbar(root, maximum=1.0)
    bar.pack(fill="x", padx=26)
    buttons = tk.Frame(root, bg=BG)
    buttons.pack(fill="x", padx=26, pady=14)

    def say(text, frac=None):
        def ui():
            if text:
                log.insert("end", text + "\n")
                log.see("end")
            if frac is not None:
                bar["value"] = frac
        root.after(0, ui)

    if not uninstalling:
        def scan():
            found = find_isos()
            if found and not iso.get():
                root.after(0, lambda: iso.set(found[0]))
                say(f"Found your ISO: {found[0]}")
            elif not found:
                say("No Lethal Alliance ISO found in Downloads, Desktop, Documents or Games: pick it with Browse.")
        say("Looking for your ISO...")
        threading.Thread(target=scan, daemon=True).start()

    go = tk.Button(buttons, text="Uninstall" if uninstalling else "Install", bg=ACCENT, fg="#000000",
                   activebackground=FG, relief="flat", font=("Segoe UI", 11, "bold"), padx=26, pady=6)
    go.pack(side="right")
    close = tk.Button(buttons, text="Close", command=root.destroy, bg=PANEL, fg=FG, relief="flat", font=font, padx=18, pady=6)
    close.pack(side="right", padx=(0, 10))
    play = tk.Button(buttons, text="Play", bg=PANEL, fg=FG, relief="flat", font=font, padx=18, pady=6)

    def start():
        if uninstalling:
            go.config(state="disabled")
            threading.Thread(target=lambda: uninstall(folder.get(), opt["saves"].get(), opt["iso"].get(), say),
                             daemon=True).start()
            return
        if iso_game_id(iso.get()) != GAME_ID:
            say("That file is not Star Wars: Lethal Alliance (Europe, ULES00599). Pick your own dump of the game.")
            return
        go.config(state="disabled")

        def work():
            try:
                ok = install(folder.get(), iso.get(), opt["zig"].get(), opt["build"].get(), opt["shortcuts"].get(), say)
            except OSError as e:
                say(f"Stopped: {e}")
                ok = False
            if ok:
                def show_play():
                    play.config(command=lambda: (subprocess.Popen([os.path.join(folder.get(), "LethalAllianceMenu.exe")],
                                                                  cwd=folder.get()), root.destroy()))
                    play.pack(side="right", padx=(0, 10))
                root.after(0, show_play)
        threading.Thread(target=work, daemon=True).start()

    go.config(command=start)
    root.mainloop()


def main(argv):
    uninstalling = "--uninstall" in argv or os.path.basename(sys.executable).lower().startswith("uninstall")
    if "--yes" in argv:                                  # unattended, for tests
        def arg(name):
            return argv[argv.index(name) + 1] if name in argv else None

        def say(text, frac=None):
            if text:
                print(text, flush=True)
        if uninstalling:
            uninstall(arg("--dir"), "--saves" in argv, "--remove-iso" in argv, say)
            return 0
        if iso_game_id(arg("--iso")) != GAME_ID:
            print("not a Lethal Alliance ISO")
            return 1
        return 0 if install(arg("--dir"), arg("--iso"), "--no-zig" not in argv, "--no-build" not in argv,
                            "--no-shortcuts" not in argv, say) else 1
    gui(uninstalling)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
