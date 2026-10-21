"""Build the mod once and ship exactly that build: the zip, its copy in Documents, and the install.

    python tools/make_release.py [--no-install]

1. build.bat (it writes build\\buildid.h, the build identity the version check compares)
2. zips build\\rf4mp.exe + build\\rf4mpdriver.dll + release\\* into
   <rf4s>\\releases\\rf4mp-<date>-<commit>[-changes]-<id>.zip
3. copies the zip to <Documents> (older rf4mp-*.zip there are removed)
4. installs the same two files into <rf4s> (install.py) unless RF4S.exe is running (then it says so)
The installed files and the zip are therefore one build: they always connect to each other.
"""
import datetime
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent          # ...\rf4s\multiplayer
GAME = REPO.parent                                       # ...\rf4s (holds RF4S.exe)
RELEASES = GAME / "releases"
DOCUMENTS = GAME.parent                                  # ...\Documents
FILES = ("rf4mp.exe", "rf4mpdriver.dll")


def build_id():
    """(commit, dirty, id) from build\\buildid.h; without git the id is the DLL's FNV-1a hash (as the mod does)."""
    text = (REPO / "build" / "buildid.h").read_text()
    get = lambda k: re.search(r"#define %s (.*)" % k, text).group(1).strip()
    bid = int(get("MP_BUILD_ID").rstrip("ULul"), 0)
    commit, dirty = get("MP_BUILD_COMMIT").strip('"'), get("MP_BUILD_DIRTY") == "1"
    if not bid:
        h = 0xCBF29CE484222325
        for b in (REPO / "build" / "rf4mpdriver.dll").read_bytes():
            h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
        bid, commit = h, "nogit"
    return commit, dirty, bid


def rf4s_running():
    out = subprocess.run(["tasklist", "/FI", "IMAGENAME eq RF4S.exe", "/NH"], capture_output=True, text=True).stdout
    return "RF4S.exe" in out


def main():
    r = subprocess.run(["cmd", "/c", str(REPO / "build.bat")], capture_output=True, text=True)
    print(r.stdout.strip().splitlines()[-1] if r.stdout.strip() else "")
    if r.returncode or "BUILT" not in r.stdout:
        print(r.stdout + r.stderr)
        print("build failed; nothing released")
        return 1
    # the optional UDP relay (DESIGN.md section 4): shipped next to the game files, never installed
    r = subprocess.run(["cmd", "/c", str(REPO / "relay" / "build_relay.bat")], capture_output=True, text=True)
    if r.returncode or "BUILT" not in r.stdout:
        print(r.stdout + r.stderr)
        print("relay build failed; nothing released")
        return 1
    commit, dirty, bid = build_id()
    name = "rf4mp-%s-%s%s-%08x.zip" % (datetime.date.today().isoformat(), commit, "-changes" if dirty else "", bid >> 32)
    RELEASES.mkdir(exist_ok=True)
    zpath = RELEASES / name
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
        for f in FILES:
            z.write(REPO / "build" / f, f)
        z.write(REPO / "build" / "rf4mp_relay.exe", "relay/rf4mp_relay.exe")
        z.write(REPO / "relay" / "rf4mp_relay.c", "relay/rf4mp_relay.c")   # for building it on a Linux VPS
        for f in sorted((REPO / "release").iterdir()):
            if f.is_file():
                z.write(f, f.name)
    print(f"zip: {zpath}")
    for old in DOCUMENTS.glob("rf4mp-*.zip"):
        if old.name != name:
            old.unlink()
            print(f"removed {old}")
    shutil.copy2(zpath, DOCUMENTS / name)
    print(f"copied to {DOCUMENTS / name}")
    if "--no-install" in sys.argv:
        print("install skipped (--no-install)")
    elif rf4s_running():
        print(f"RF4S.exe is running: install pending (once it is closed, copy {' and '.join(FILES)} from the zip into {GAME})")
    else:
        subprocess.run([sys.executable, str(REPO / "install.py"), str(GAME)], check=False)
    if dirty:
        print("note: built with uncommitted changes (the id covers them; commit for a clean label)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
