"""Install or remove the RF4S multiplayer proxy.

    python install.py <game folder>            install build/emotedriver.dll
    python install.py <game folder> --remove   restore the original emotedriver.dll

Install renames the game's emotedriver.dll to emotedriver_orig.dll (once) and copies the proxy in.
"""
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    game = Path(sys.argv[1])
    exe, dll, orig = game / "RF4S.exe", game / "emotedriver.dll", game / "emotedriver_orig.dll"
    if not exe.is_file():
        print(f"no RF4S.exe in {game}")
        return 1
    if "--remove" in sys.argv:
        if orig.is_file():
            dll.unlink(missing_ok=True)
            orig.rename(dll)
            print("restored the original emotedriver.dll")
        else:
            print("not installed")
        return 0
    built = HERE / "build" / "emotedriver.dll"
    if not built.is_file():
        print("build first (build.bat)")
        return 1
    if not orig.is_file():
        dll.rename(orig)
    shutil.copy2(built, dll)
    ini = game / "rf4mp.ini"
    if not ini.is_file():
        shutil.copy2(HERE / "rf4mp.ini.example", ini)
    print(f"installed; edit {ini} (mode=host or mode=guest)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
