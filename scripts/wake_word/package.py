"""Makes a folder with the trainer that runs on any Windows computer, and a desktop icon for it.

    python -m venv .venv
    .venv\\Scripts\\pip install -r scripts\\wake_word\\requirements.txt
    .venv\\Scripts\\python scripts\\wake_word\\package.py C:\\somewhere [--icon]

The folder is all there is: deleting it and the icon removes the program. Recordings and trained
networks are in %LOCALAPPDATA%\\IrisWakeWord and stay.
"""
import argparse
import pathlib
import subprocess
import sys
import tempfile

import PyInstaller.__main__

HERE = pathlib.Path(__file__).resolve().parent
NAME = "IrisWakeWord"


def make_icon(program):
    script = ("$s = (New-Object -ComObject WScript.Shell).CreateShortcut("
              "(Join-Path ([Environment]::GetFolderPath('Desktop')) '训练唤醒词.lnk'));"
              f"$s.TargetPath = '{program}'; $s.WorkingDirectory = '{program.parent}'; $s.Save()")
    subprocess.run(["powershell", "-NoProfile", "-Command", script], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("folder", type=pathlib.Path)
    parser.add_argument("--icon", action="store_true", help="put an icon on the desktop")
    args = parser.parse_args()
    if sys.platform != "win32":
        sys.exit("Windows only")
    with tempfile.TemporaryDirectory() as work:
        PyInstaller.__main__.run([
            str(HERE / "app.py"), "--name", NAME, "--onedir", "--noconsole", "--noconfirm",
            "--distpath", str(args.folder), "--workpath", work, "--specpath", work,
            *(part for name in ("page.html", "base.xwn", "base.npz")
              for part in ("--add-data", f"{HERE / name};."))])
    program = args.folder.resolve() / NAME / f"{NAME}.exe"
    if args.icon:
        make_icon(program)
    print(program)


if __name__ == "__main__":
    main()
