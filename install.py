"""Install or remove the RF4S multiplayer mod. No game file is replaced.

    python install.py <game folder>            copy rf4mpdriver.dll and rf4mp.exe into the game folder
    python install.py <game folder> --remove   delete them again (and switch the direct start off)
    python install.py <game folder> --direct-start      also load the mod when RF4S.exe is started directly

Start the game with rf4mp.exe to play with the mod; RF4S.exe on its own is the unmodded game.
rf4mp.exe starts RF4S.exe and points its import of emotedriver.dll at rf4mpdriver.dll in memory only;
the mod forwards every call to the game's own emotedriver.dll.

The direct start (--direct-start; rf4mp.exe --install-direct-start does the same) puts the stub
build/direct/emotedriver.dll in place of the game's emotedriver.dll, renamed emotedriver_game.dll, so the
mod also loads when something else starts RF4S.exe (the Archipelago client). --remove undoes it.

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


MARKER = b"RF4MP-DIRECT-START-STUB-"


def is_stub(path):
    return path.is_file() and MARKER in path.read_bytes()


def direct_start(game, on):
    dll, own = game / "emotedriver.dll", game / "emotedriver_game.dll"
    if on:
        if dll.is_file() and not is_stub(dll):   # the game's own (first time, or put back by Steam)
            dll.replace(own)
        elif not own.is_file():
            print("the game's own emotedriver.dll is missing; let Steam verify the game files first")
            return 1
        shutil.copy2(HERE / "build" / "direct" / "emotedriver.dll", dll)
        print("direct start on: the mod also loads when RF4S.exe is started directly")
        return 0
    if own.is_file():
        if dll.is_file() and not is_stub(dll):
            own.unlink()
        else:
            own.replace(dll)
        print("direct start off: emotedriver.dll is the game's own again")
    return 0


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
        direct_start(game, False)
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
    if "--direct-start" in sys.argv and direct_start(game, True):
        return 1
    print(f"installed; start the game with {game / 'rf4mp.exe'} (it writes {game / 'rf4mp.ini'} if there is none)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
