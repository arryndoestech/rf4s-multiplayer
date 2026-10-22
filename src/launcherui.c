/* The launcher window (DESIGN.md section 3 "Launcher window"): what a player chose in rf4mp.ini [mp] by
 * hand before, in a small dialog shown when rf4mp.exe starts without a mode (launcher.c decides).
 *
 * Plain Win32 controls in a dialog template (launcher.rc), so it runs the same under Wine; dialog units
 * follow the font and the system DPI. The settings logic is launcher_cfg.h (offline-tested): this file
 * only moves values between the controls, the ini and the environment. Start writes the chosen mode's
 * keys into rf4mp.ini (or, for an extra guest game on this PC, only variables) and closes the window;
 * launcher.c then starts RF4S.exe as before, which inherits the variables. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "launcherui.h"
#include "launcher_cfg.h"

#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#endif

typedef struct {
    const wchar_t *gameDir, *exeDir;
    wchar_t ini[MAX_PATH];
    LcSettings saved;           /* as read from the ini when the window opened */
    LcSettings chosen;          /* filled by Start */
    int slotShown;              /* the extra-game choice the name / host fields were last adjusted for */
} Ui;

static void ini_get(void *ctx, const wchar_t *key, const wchar_t *def, wchar_t *out, int n)
{
    GetPrivateProfileStringW(L"mp", key, def, out, (DWORD)n, ((Ui *)ctx)->ini);
}

static int mode_of(HWND d)
{
    return IsDlgButtonChecked(d, IDC_HOSTGAME) == BST_CHECKED ? LC_HOST
         : IsDlgButtonChecked(d, IDC_JOINGAME) == BST_CHECKED ? LC_JOIN : LC_SOLO;
}

static int slot_of(HWND d)
{
    LRESULT i = SendDlgItemMessageW(d, IDC_SLOT, CB_GETCURSEL, 0, 0);
    return i == 1 ? 2 : i == 2 ? 3 : 1;
}

static void enable(HWND d, int id, int on) { EnableWindow(GetDlgItem(d, id), on); }

/* What Start will do, under the buttons. */
static void update(HWND d)
{
    int m = mode_of(d), slot = slot_of(d);
    const wchar_t *hint;
    enable(d, IDC_HOSTLBL, m == LC_JOIN); enable(d, IDC_HOST, m == LC_JOIN); enable(d, IDC_PASTE, m == LC_JOIN);
    enable(d, IDC_RELAYLBL, m != LC_SOLO); enable(d, IDC_RELAY, m != LC_SOLO);
    enable(d, IDC_NAMELBL, m != LC_SOLO); enable(d, IDC_NAME, m != LC_SOLO);
    enable(d, IDC_GENDERLBL, m == LC_JOIN); enable(d, IDC_GENDER, m == LC_JOIN);
    enable(d, IDC_PORTLBL, m != LC_SOLO); enable(d, IDC_PORT, m != LC_SOLO);
    enable(d, IDC_UPNP, m == LC_HOST);
    enable(d, IDC_SLOTLBL, m == LC_JOIN); enable(d, IDC_SLOT, m == LC_JOIN);
    if (m == LC_SOLO)
        hint = L"The normal game with your own saves; no other players. Saved in rf4mp.ini for next time.";
    else if (m == LC_HOST)
        hint = L"Load your save (a new game: save it once at the diary first). Then press F9 in the game: "
               L"it shows the join address and the join code to give your friends. Saved in rf4mp.ini for next time.";
    else if (slot > 1)
        hint = L"Another game on this PC joins the host game running here (127.0.0.1). It has its own player, "
               L"its own copy of the host's files and its own log. Nothing is saved in rf4mp.ini.";
    else
        hint = L"Start when the host is in their world, then press STORY MODE on the title. You play on a copy "
               L"of the host's saves: yours are not touched. Saved in rf4mp.ini for next time.";
    SetDlgItemTextW(d, IDC_HINT, hint);
}

/* Switching the extra-game choice offers the .bat files' names and 127.0.0.1, and puts the saved values
 * back when switching to this PC's player, unless the player typed something else meanwhile. */
static void slot_changed(HWND d, Ui *u)
{
    wchar_t name[LC_NAME_CH], host[LC_HOST_CH];
    int slot = slot_of(d), was = u->slotShown;
    if (slot == was) return;
    GetDlgItemTextW(d, IDC_NAME, name, LC_NAME_CH);
    GetDlgItemTextW(d, IDC_HOST, host, LC_HOST_CH);
    if (!wcscmp(name, was > 1 ? lc_slot_name(was) : u->saved.name))
        SetDlgItemTextW(d, IDC_NAME, slot > 1 ? lc_slot_name(slot) : u->saved.name);
    if (slot > 1 && !host[0]) SetDlgItemTextW(d, IDC_HOST, L"127.0.0.1");
    else if (slot == 1 && was > 1 && !wcscmp(host, L"127.0.0.1") && wcscmp(u->saved.host, L"127.0.0.1"))
        SetDlgItemTextW(d, IDC_HOST, u->saved.host);
    u->slotShown = slot;
}

static void init_dialog(HWND d, Ui *u, const char *label)
{
    wchar_t title[96], num[12];
    const LcSettings *s = &u->saved;
    _snwprintf(title, 95, L"RF4S multiplayer - build %S", label && label[0] ? label : "unknown");
    title[95] = 0;
    SetWindowTextW(d, title);
    CheckRadioButton(d, IDC_SOLO, IDC_JOINGAME, s->mode == LC_HOST ? IDC_HOSTGAME : s->mode == LC_JOIN ? IDC_JOINGAME : IDC_SOLO);
    SendDlgItemMessageW(d, IDC_HOST, EM_LIMITTEXT, LC_HOST_CH - 1, 0);
    SendDlgItemMessageW(d, IDC_RELAY, EM_LIMITTEXT, LC_RELAY_CH - 1, 0);
    SendDlgItemMessageW(d, IDC_NAME, EM_LIMITTEXT, LC_NAME_CH - 1, 0);
    SendDlgItemMessageW(d, IDC_PORT, EM_LIMITTEXT, 5, 0);
    SendDlgItemMessageW(d, IDC_HOST, EM_SETCUEBANNER, TRUE, (LPARAM)L"e.g. 203.0.113.7, or a join code");
    SendDlgItemMessageW(d, IDC_RELAY, EM_SETCUEBANNER, TRUE, (LPARAM)L"name:47775 (only if you use a relay)");
    SendDlgItemMessageW(d, IDC_NAME, EM_SETCUEBANNER, TRUE, (LPARAM)L"your Windows user name");
    SetDlgItemTextW(d, IDC_HOST, s->host);
    SetDlgItemTextW(d, IDC_RELAY, s->relay);
    SetDlgItemTextW(d, IDC_NAME, s->slot > 1 ? lc_slot_name(s->slot) : s->name);
    lc_num(num, s->port);
    SetDlgItemTextW(d, IDC_PORT, num);
    CheckDlgButton(d, IDC_UPNP, s->upnp ? BST_CHECKED : BST_UNCHECKED);
    SendDlgItemMessageW(d, IDC_GENDER, CB_ADDSTRING, 0, (LPARAM)L"As saved");
    SendDlgItemMessageW(d, IDC_GENDER, CB_ADDSTRING, 0, (LPARAM)L"Lest");
    SendDlgItemMessageW(d, IDC_GENDER, CB_ADDSTRING, 0, (LPARAM)L"Frey");
    SendDlgItemMessageW(d, IDC_GENDER, CB_SETCURSEL, s->gender == LC_LEST ? 1 : s->gender == LC_FREY ? 2 : 0, 0);
    SendDlgItemMessageW(d, IDC_SLOT, CB_ADDSTRING, 0, (LPARAM)L"No (this PC's own player)");
    SendDlgItemMessageW(d, IDC_SLOT, CB_ADDSTRING, 0, (LPARAM)L"A second guest game here (guest 2)");
    SendDlgItemMessageW(d, IDC_SLOT, CB_ADDSTRING, 0, (LPARAM)L"A third guest game here (guest 3)");
    SendDlgItemMessageW(d, IDC_SLOT, CB_SETCURSEL, s->slot == 2 ? 1 : s->slot == 3 ? 2 : 0, 0);
    u->slotShown = s->slot;
    update(d);
}

/* The controls into u->chosen; 0 (with a message, the field focused) when they cannot start. */
static int read_controls(HWND d, Ui *u)
{
    LcSettings *s = &u->chosen;
    wchar_t num[16];
    const wchar_t *why;
    LRESULT g;
    *s = u->saved;
    s->mode = mode_of(d);
    GetDlgItemTextW(d, IDC_HOST, s->host, LC_HOST_CH);   lc_trim(s->host);
    GetDlgItemTextW(d, IDC_RELAY, s->relay, LC_RELAY_CH); lc_trim(s->relay);
    GetDlgItemTextW(d, IDC_NAME, s->name, LC_NAME_CH);   lc_trim(s->name);
    GetDlgItemTextW(d, IDC_PORT, num, 16);
    s->port = lc_parse_port(num);
    s->upnp = IsDlgButtonChecked(d, IDC_UPNP) == BST_CHECKED;
    g = SendDlgItemMessageW(d, IDC_GENDER, CB_GETCURSEL, 0, 0);
    s->gender = g == 1 ? LC_LEST : g == 2 ? LC_FREY : LC_GENDER_SAVED;
    s->slot = s->mode == LC_JOIN ? slot_of(d) : 1;
    if ((why = lc_check(s)) != NULL) {
        MessageBoxW(d, why, L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION);
        SetFocus(GetDlgItem(d, s->mode == LC_JOIN && !s->host[0] ? IDC_HOST : IDC_PORT));
        return 0;
    }
    return 1;
}

static void paste(HWND d)
{
    wchar_t text[LC_HOST_CH] = L"";
    if (OpenClipboard(d)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        const wchar_t *p = h ? (const wchar_t *)GlobalLock(h) : NULL;
        if (p) { lc_copy(text, LC_HOST_CH, p); GlobalUnlock(h); }
        CloseClipboard();
    }
    lc_trim(text);
    if (!text[0]) { MessageBoxW(d, L"The clipboard holds no text. Copy the host's join address or join code first.", L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION); return; }
    SetDlgItemTextW(d, IDC_HOST, text);
}

static void open_path(HWND d, const wchar_t *path)
{
    if ((INT_PTR)ShellExecuteW(d, L"open", path, NULL, NULL, SW_SHOWNORMAL) <= 32) {
        wchar_t msg[MAX_PATH + 64];
        _snwprintf(msg, MAX_PATH + 63, L"Could not open\n%s", path);
        msg[MAX_PATH + 63] = 0;
        MessageBoxW(d, msg, L"RF4S multiplayer", MB_OK | MB_ICONWARNING);
    }
}

/* The game folder with the newest rf4mp_*.log selected (older logs are in rf4mp\logs). */
static void open_logs(HWND d, Ui *u)
{
    wchar_t pat[MAX_PATH], best[MAX_PATH] = L"", args[MAX_PATH + 16];
    WIN32_FIND_DATAW fd;
    FILETIME newest = { 0, 0 };
    HANDLE f;
    _snwprintf(pat, MAX_PATH - 1, L"%s\\rf4mp_*.log", u->gameDir);
    pat[MAX_PATH - 1] = 0;
    if ((f = FindFirstFileW(pat, &fd)) != INVALID_HANDLE_VALUE) {
        do if (CompareFileTime(&fd.ftLastWriteTime, &newest) > 0) {
            newest = fd.ftLastWriteTime;
            _snwprintf(best, MAX_PATH - 1, L"%s\\%s", u->gameDir, fd.cFileName);
            best[MAX_PATH - 1] = 0;
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    if (!best[0]) { open_path(d, u->gameDir); return; }
    _snwprintf(args, MAX_PATH + 15, L"/select,\"%s\"", best);
    args[MAX_PATH + 15] = 0;
    if ((INT_PTR)ShellExecuteW(d, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL) <= 32) open_path(d, u->gameDir);
}

static void bug_report(HWND d, Ui *u)
{
    wchar_t path[MAX_PATH];
    if (MessageBoxW(d, L"A bug report is made in the game: press Ctrl+F12 right when something goes wrong (the game "
                       L"window in front), or open F9 > Bug report, write a few words and press \"Make bug report\".\n\n"
                       L"It saves one zip in rf4mp\\reports in the game folder (a screenshot, the logs, any crash reports "
                       L"and rf4mp.ini). Send that zip.\n\nIf the game crashed, its crash report is in rf4mp\\crashes; "
                       L"the next bug report includes it.\n\nOpen the reports folder now?",
                    L"Bug report", MB_YESNO | MB_ICONINFORMATION) != IDYES) return;
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp", u->gameDir); path[MAX_PATH - 1] = 0;
    CreateDirectoryW(path, NULL);
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp\\reports", u->gameDir); path[MAX_PATH - 1] = 0;
    CreateDirectoryW(path, NULL);
    open_path(d, path);
}

static void help(HWND d, Ui *u)
{
    wchar_t path[MAX_PATH];
    _snwprintf(path, MAX_PATH - 1, L"%s\\HOW TO PLAY.txt", u->exeDir); path[MAX_PATH - 1] = 0;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        _snwprintf(path, MAX_PATH - 1, L"%s\\HOW TO PLAY.txt", u->gameDir); path[MAX_PATH - 1] = 0;
    }
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) { open_path(d, path); return; }
    MessageBoxW(d, L"HOW TO PLAY.txt is in the mod's zip.\n\n"
                   L"Host: choose Host a game, start, load your save, press F9 and give your friends the join address "
                   L"(or the join code).\nGuest: choose Join a game, paste that address or code, start once the host is "
                   L"in their world, and press STORY MODE on the title.",
                L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION);
}

static INT_PTR CALLBACK dlg_proc(HWND d, UINT msg, WPARAM wp, LPARAM lp)
{
    Ui *u = (Ui *)GetWindowLongPtrW(d, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        void **args = (void **)lp;
        u = (Ui *)args[0];
        SetWindowLongPtrW(d, DWLP_USER, (LONG_PTR)u);
        init_dialog(d, u, (const char *)args[1]);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_SOLO: case IDC_HOSTGAME: case IDC_JOINGAME: update(d); return TRUE;
        case IDC_SLOT: if (HIWORD(wp) == CBN_SELCHANGE) { slot_changed(d, u); update(d); } return TRUE;
        case IDC_PASTE:   paste(d); return TRUE;
        case IDC_LOGS:    open_logs(d, u); return TRUE;
        case IDC_REPORT:  bug_report(d, u); return TRUE;
        case IDC_HELPTXT: help(d, u); return TRUE;
        case IDOK:        if (read_controls(d, u)) EndDialog(d, IDOK); return TRUE;
        case IDCANCEL:    EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

int launcherui_run(const wchar_t *gameDir, const wchar_t *exeDir, const char *label)
{
    static Ui u;
    static LcPlan plan;
    void *args[2];
    DWORD err = 0;
    memset(&u, 0, sizeof u);
    u.gameDir = gameDir;
    u.exeDir = exeDir;
    _snwprintf(u.ini, MAX_PATH - 1, L"%s\\rf4mp.ini", gameDir);
    u.ini[MAX_PATH - 1] = 0;
    lc_load(&u.saved, ini_get, &u);
    args[0] = &u;
    args[1] = (void *)label;
    if (DialogBoxParamW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDD_LAUNCHER), NULL, dlg_proc, (LPARAM)args) != IDOK)
        return 0;
    lc_plan(&u.chosen, &plan);
    if (!lc_apply(&plan, u.ini, &err)) {   /* e.g. a read-only game folder: this start only, through variables */
        wchar_t msg[MAX_PATH + 160];
        _snwprintf(msg, MAX_PATH + 159, L"Could not save the settings in\n%s\n(error %lu).\n\n"
                   L"The game starts with them this time; next time the window shows the old ones.", u.ini, err);
        msg[MAX_PATH + 159] = 0;
        MessageBoxW(NULL, msg, L"RF4S multiplayer", MB_OK | MB_ICONWARNING);
        lc_plan_env_only(&u.chosen, &plan);
        lc_apply(&plan, u.ini, &err);
    }
    return 1;
}
