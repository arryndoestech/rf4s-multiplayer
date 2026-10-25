# RF4S Online Multiplayer

Online co-op for Rune Factory 4 Special (PC), up to 3 players. The host's save is the world. Each
player runs their own game: you can be on different maps, and menus, dialogue and the camera are your
own. The shared world is kept in sync by the host: story progress, the calendar and clock, gold,
storage boxes, the fridge, the wardrobe, the shipping bin, fields, NPCs and the barn. Players on the
same map see each other. There is no dedicated server.

**Status:** being rebuilt from input lockstep to state sync (branch `state-sync`). See
[DESIGN.md](DESIGN.md), which also lists every RF4S.exe structure the mod touches, with RVAs.

The mod also carries two fixes that apply in every mode, including solo: a lighter frame limiter (much
lower CPU use) and the fix for the intermittent crash on Return to Title.

## Build and install

    cmd //c "C:\path\to\multiplayer\build.bat"
    python install.py "C:\path\to\game folder"

`install.py` copies two files into the game folder: `rf4mp.exe` (the launcher) and
`rf4mpdriver.dll` (the mod). No game file is replaced. **Start the game with `rf4mp.exe`** to play
with the mod; `RF4S.exe` on its own is the unmodded game. The launcher starts RF4S.exe and points its
import of `emotedriver.dll` at `rf4mpdriver.dll` in memory only; the mod forwards every call to the
game's own `emotedriver.dll`. `python install.py "<game folder>" --remove` deletes the two files.

The first start writes `rf4mp.ini` next to RF4S.exe with the defaults (`src/rf4mp_default.ini`, built into
rf4mp.exe; the release zip ships none, so an update never replaces a player's own). Then edit it: `mode=host` on one PC, and on the others `mode=guest` with
`host=<host ip>`. The host's router is asked to forward UDP 47774 automatically (UPnP / NAT-PMP); the F9 panel shows
the join address to give the guests, or what to forward by hand if the router refuses.

- The host plays normally and can be joined at any time.
- A guest's game downloads the host's saves at startup. Load the save the host is playing.
- Your character (level, skills, bag, equipment) is your own. The host keeps it next to its save
  (`rf4_sNN_mp.sav`) whenever the host saves. Only the host saves the world.
- The night passes when everyone is in bed.
- **Shift+F10** leaves the session.

Logs are written to `rf4mp\logs\` in the game folder (`rf4mp_host.log`, `rf4mp_guest.log`, `rf4mp_solo.log`, and the
last 5 runs of each as `-1` .. `-5`).

For script-mod compatibility diagnostics, set `RF4MP_SCRIPT_AUDIT=1` in the environment before starting
`rf4mp.exe`. The multiplayer log then records each scene the player enters, the effects the mod recognizes,
the scene policy it chose, and whether its bytecode scan was incomplete. This is diagnostic output; an
incomplete scan or an unrecognized policy means the script may need a compatibility rule in the mod.

