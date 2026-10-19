# RF4S Online Multiplayer

Two-player online co-op for Rune Factory 4 Special (PC). Both games run the same simulation in input
lockstep. The host's save is the world, and the guest gets a second player body. There is no
dedicated server.

**Status:** early. M0 to M2 are written (proxy loading, tick hook, UDP lockstep, desync hash, guest
body), but none of it is tested in game. See [DESIGN.md](DESIGN.md) for the architecture, the
milestones and every RF4S.exe structure the mod touches (with RVAs).

## Build and install

    cmd //c "C:\path\to\multiplayer\build.bat"
    python install.py "C:\path\to\game folder"

Then edit `rf4mp.ini` next to RF4S.exe: `mode=host` on one PC, and on the other `mode=guest` with
`host=<host ip>`. The host forwards UDP 47774. Both players go to the title screen, and the host
presses **F9** to start. **F10** ends the session. The log is written to `rf4mp.log` next to the exe.

    python install.py "C:\path\to\game folder" --remove
