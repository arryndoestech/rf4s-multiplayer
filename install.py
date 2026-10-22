"""Install or remove the RF4S multiplayer mod. No game file is replaced.

    python install.py <game folder>            copy rf4mpdriver.dll and rf4mp.exe into the game folder
    python install.py <game folder> --remove   delete them again

Start the game with rf4mp.exe to play with the mod; RF4S.exe on its own is the unmodded game.
rf4mp.exe starts RF4S.exe and points its import of emotedriver.dll at rf4mpdriver.dll in memory only;
the mod forwards every call to the game's own emotedriver.dll.

An install of the earlier proxy (the game's emotedriver.dll renamed to emotedriver_orig.dll and
replaced) is undone first, so the game's own emotedriver.dll is back in place.
"""
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
FILES = ("rf4mpdriver.dll", "rf4mp.exe")


def undo_old_proxy(game):
    dll, orig = game / "emotedriver.dll", game / "emotedriver_orig.dll"
    if orig.is_file():
        dll.unlink(missing_ok=True)
        orig.rename(dll)
        print("restored the game's own emotedriver.dll (earlier install replaced it)")


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    game = Path(sys.argv[1])
    if not (game / "RF4S.exe").is_file():
        print(f"no RF4S.exe in {game}")
        return 1
    undo_old_proxy(game)
    if "--remove" in sys.argv:
        for f in FILES:
            (game / f).unlink(missing_ok=True)
        print("removed; RF4S.exe is the unmodded game (rf4mp.ini and the rf4mp folder with the logs are left)")
        return 0
    for f in FILES:
        if not (HERE / "build" / f).is_file():
            print(f"build first (build.bat): build\\{f} is missing")
            return 1
    for f in FILES:
        shutil.copy2(HERE / "build" / f, game / f)
    ini = game / "rf4mp.ini"
    if not ini.is_file():
        shutil.copy2(HERE / "rf4mp.ini.example", ini)
    print(f"installed; start the game with {game / 'rf4mp.exe'} (settings: {ini})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
