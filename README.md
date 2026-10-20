# RF4S Online Multiplayer

Two-player online co-op for Rune Factory 4 Special (PC). Both games run the same simulation in input
lockstep. The host's save is the world, and the guest gets a second player body. There is no
dedicated server.

**Status:** the two-instance loopback test passes. The guest joins at startup and receives the host's
save folder, and both games run the title, load and field in lockstep with no desyncs. The guest body
spawns on both. Camera, menus and the guest's own inventory are next (see [DESIGN.md](DESIGN.md), which
also lists every RF4S.exe structure the mod touches, with RVAs).

The mod also carries two fixes that apply in every mode, including solo: a lighter frame limiter (much
lower CPU use) and the fix for the intermittent crash on Return to Title.

## Build and install

    cmd //c "C:\path\to\multiplayer\build.bat"
    python install.py "C:\path\to\game folder"

Then edit `rf4mp.ini` next to RF4S.exe: `mode=host` on one PC, and on the other `mode=guest` with
`host=<host ip>`. The host forwards UDP 47774. The host starts first; its game waits on the first frame
for player 2 (**F10** plays solo). When the guest starts, it receives the host's saves and both games
start together. Only the host uses the title menus. **Shift+F10** ends a session. Logs are written to
`rf4mp_host.log`, `rf4mp_guest.log` or `rf4mp_solo.log` next to the exe.

    python install.py "C:\path\to\game folder" --remove
