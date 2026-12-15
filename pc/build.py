#!/usr/bin/env python3
"""Builds the WiiTTP PC binary with PyInstaller (pip install pyinstaller pywebview).

  python pc/build.py [--version 1.2.0]

The version defaults to VERSION in the Makefile, so the Wii app and the PC app share one number.
Output: dist/WiiTTP-PC-<platform>[.exe]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAMES = {"win32": "WiiTTP-PC-windows-x64.exe", "darwin": "WiiTTP-PC-macos", "linux": "WiiTTP-PC-linux-x64"}


def makefile_version():
    with open(os.path.join(ROOT, "Makefile"), encoding="utf-8") as f:
        m = re.search(r"^VERSION\s*\?=\s*(\S+)", f.read(), re.M)
    return m.group(1) if m else "0.0.0"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", default=makefile_version())
    a = ap.parse_args()

    with open(os.path.join(ROOT, "pc", "_version.py"), "w", encoding="utf-8") as f:
        f.write(f'VERSION = "{a.version}"\n')

    work = os.path.join(ROOT, "build", "pc")
    os.makedirs(work, exist_ok=True)
    stamp = os.path.join(work, "wiittp-version.txt")
    with open(stamp, "w", encoding="utf-8") as f:
        f.write(a.version)
    dist = os.path.join(ROOT, "dist")
    ui = os.path.join(ROOT, "data", "index.html")
    subprocess.run([sys.executable, "-m", "PyInstaller", "--noconfirm", "--onefile", "--windowed",
                    "--name", "WiiTTP-PC", "--distpath", work, "--workpath", work, "--specpath", work,
                    "--paths", os.path.join(ROOT, "pc"),
                    "--add-data", f"{ui}{os.pathsep}.",
                    "--add-data", f"{stamp}{os.pathsep}.",
                    # pythonnet loads .NET through clr_loader, which needs cffi's compiled backend;
                    # PyInstaller does not see that import on every Python version.
                    "--hidden-import", "_cffi_backend",
                    "--collect-all", "clr_loader",
                    "--collect-all", "pythonnet",
                    os.path.join(ROOT, "pc", "wiittp_pc.py")], check=True)

    os.makedirs(dist, exist_ok=True)
    built = os.path.join(work, "WiiTTP-PC" + (".exe" if os.name == "nt" else ""))
    out = os.path.join(dist, NAMES.get(sys.platform, "WiiTTP-PC"))
    shutil.copyfile(built, out)
    if os.name != "nt":
        os.chmod(out, 0o755)
    print(f"{out}  (version {a.version})")


if __name__ == "__main__":
    main()
