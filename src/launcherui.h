/* The launcher window (launcherui.c, DESIGN.md section 3 "Launcher window"): control ids shared with
 * launcher.rc, and the entry point launcher.c calls. */
#ifndef LAUNCHERUI_H
#define LAUNCHERUI_H

#define IDD_LAUNCHER   100
#define IDC_SOLO       1001
#define IDC_HOSTGAME   1002
#define IDC_JOINGAME   1003
#define IDC_HOST       1010
#define IDC_HOSTLBL    1011
#define IDC_PASTE      1012
#define IDC_RELAY      1013
#define IDC_RELAYLBL   1014
#define IDC_NAME       1020
#define IDC_NAMELBL    1021
#define IDC_GENDER     1022
#define IDC_GENDERLBL  1023
#define IDC_PORT       1030
#define IDC_PORTLBL    1031
#define IDC_UPNP       1032
#define IDC_SLOT       1033
#define IDC_SLOTLBL    1034
#define IDC_HINT       1040
#define IDC_LOGS       1050
#define IDC_REPORT     1051
#define IDC_HELPTXT    1052

#ifndef RC_INVOKED
#include <wchar.h>
/* Shows the window. gameDir: the folder with RF4S.exe and rf4mp.ini; exeDir: rf4mp.exe's folder (HOW TO
 * PLAY.txt); label: the mod build for the title. Returns 1 when Start was pressed (the chosen settings
 * are then in rf4mp.ini and/or this process's environment, which RF4S.exe inherits), 0 to quit. */
int launcherui_run(const wchar_t *gameDir, const wchar_t *exeDir, const char *label);
#endif
#endif
