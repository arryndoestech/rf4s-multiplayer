/* The launcher window (launcherui.c, DESIGN.md section 3 "Launcher window"): its child control ids, and
 * the entry point launcher.c calls. Tab order is the creation order in launcherui.c. */
#ifndef LAUNCHERUI_H
#define LAUNCHERUI_H

#define IDC_SOLO       1001   /* the three mode cards, in LC_SOLO / LC_HOST / LC_JOIN order */
#define IDC_HOSTGAME   1002
#define IDC_JOINGAME   1003
#define IDC_MODELBL    1004   /* no longer created (the "How do you want to play?" line was removed) */
#define IDC_HOST       1010
#define IDC_HOSTLBL    1011
#define IDC_PASTE      1012
#define IDC_RELAY      1013
#define IDC_RELAYLBL   1014
#define IDC_PASS       1015   /* joinapprove: the session password (masked) */
#define IDC_PASSLBL    1016
#define IDC_NAME       1020
#define IDC_NAMELBL    1021
#define IDC_GENDERLBL  1023
#define IDC_GENDER0    1024   /* character chips: Lest, Frey (1024, 1025); neither = as saved */
#define IDC_PORT       1030
#define IDC_PORTLBL    1031
#define IDC_UPNP       1032
#define IDC_IGNOREVER  1033
#define IDC_SLOTLBL    1034
#define IDC_SLOT1      1035   /* extra-game chips: this PC's player, guest 2, guest 3 (1035..1037) */
#define IDC_ADVANCED   1039
#define IDC_HINT       1040
#define IDC_FIXLBL     1041   /* under Advanced, every mode: the game fixes of rf4mp.ini [fixes] (fixes.c) */
#define IDC_FIXLIMIT   1042
#define IDC_FIXTITLE   1043
#define IDC_FIXMAZE    1045   /* maze_minimap_fix */
#define IDC_APTRUST    1044   /* join, under Advanced: trust the host's Archipelago patches */
#define IDC_LOGS       1050
#define IDC_REPORT     1051
#define IDC_VSCROLL    1053   /* the scroll bar of the strip between the header band and the button bar */
#define IDC_HELPTXT    1052   /* no longer created (the Help button was removed) */
/* Start = IDOK, Quit = IDCANCEL */

#ifndef RC_INVOKED
#include <wchar.h>
/* Shows the window. gameDir: the folder with RF4S.exe and rf4mp.ini; exeDir: rf4mp.exe's folder (HOW TO
 * PLAY.txt); label: the mod build for the title. Returns 1 when Start was pressed (the chosen settings
 * are then in rf4mp.ini and/or this process's environment, which RF4S.exe inherits), 0 to quit. */
int launcherui_run(const wchar_t *gameDir, const wchar_t *exeDir, const char *label);
#endif
#endif
