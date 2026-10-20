/* options.c - session options, toggleable at runtime (F9 opens the window).
 *
 * Session options belong to the host: it edits them, keeps them in rf4mp.ini [options], and sends
 * them to every guest (mp.c, M_OPTIONS) on join and on every change; a guest's window shows them
 * greyed out. "This PC" options are each player's own. mp.c applies a change on the game thread
 * when options_version() moves. The window runs on its own thread with its own message loop, so it
 * works while the game thread is busy, and never touches game memory. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "options.h"

typedef struct { const char *key, *label; int session, def; } OptDesc;

static const OptDesc s_desc[OPT_COUNT] = {
    { "shared_gold",      "Shared gold (off: everyone has their own money)",             1, 1 },
    { "shared_materials", "Shared lumber, stone and compost (off: everyone has their own)", 1, 1 },
    { "friendly_fire",    "Friendly fire: attacks and spells hurt other players (PvP)",  1, 0 },
    { "sleep_together",   "The night needs everyone in bed (off: the host's bed decides)", 1, 1 },
    { "show_players",     "Show the other players on my map",                            0, 1 },
};

static volatile LONG s_val[OPT_COUNT];
static volatile LONG s_version;
static volatile LONG s_isGuest;
static char s_ini[MAX_PATH];
static HWND s_wnd, s_box[OPT_COUNT], s_note;
static HANDLE s_thread;

void options_load(const char *ini, int isGuest)
{
    int i;
    strncpy(s_ini, ini, sizeof s_ini - 1);
    s_isGuest = isGuest;
    for (i = 0; i < OPT_COUNT; i++)
        s_val[i] = GetPrivateProfileIntA("options", s_desc[i].key, s_desc[i].def, s_ini) != 0;
    InterlockedIncrement(&s_version);
}

int  options_get(int id)      { return id >= 0 && id < OPT_COUNT ? (int)s_val[id] : 0; }
int  options_version(void)    { return (int)s_version; }
int  options_is_session(int id) { return id >= 0 && id < OPT_COUNT && s_desc[id].session; }
const char *options_key(int id) { return id >= 0 && id < OPT_COUNT ? s_desc[id].key : "?"; }

static void refresh_window(void)
{
    int i;
    if (!s_wnd) return;
    for (i = 0; i < OPT_COUNT; i++) {
        SendMessageA(s_box[i], BM_SETCHECK, s_val[i] ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(s_box[i], !(s_isGuest && s_desc[i].session));
    }
}

void options_set(int id, int on)
{
    char v[4];
    if (id < 0 || id >= OPT_COUNT || s_val[id] == (on != 0)) return;
    s_val[id] = on != 0;
    if (!(s_isGuest && s_desc[id].session)) {   /* a guest never stores the host's choices */
        snprintf(v, sizeof v, "%d", on != 0);
        WritePrivateProfileStringA("options", s_desc[id].key, v, s_ini);
    }
    InterlockedIncrement(&s_version);
    if (s_wnd) PostMessageA(s_wnd, WM_APP, 0, 0);
}

/* the host's session options as bits (M_OPTIONS) */
uint32_t options_session_bits(void)
{
    uint32_t b = 0;
    int i;
    for (i = 0; i < OPT_COUNT; i++) if (s_desc[i].session && s_val[i]) b |= 1u << i;
    return b;
}

void options_apply_session_bits(uint32_t b)
{
    int i;
    for (i = 0; i < OPT_COUNT; i++) if (s_desc[i].session) options_set(i, (b >> i) & 1);
}

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_COMMAND:
        if (HIWORD(wp) == BN_CLICKED && LOWORD(wp) >= 100 && LOWORD(wp) < 100 + OPT_COUNT) {
            int id = LOWORD(wp) - 100;
            options_set(id, SendMessageA((HWND)lp, BM_GETCHECK, 0, 0) == BST_CHECKED);
        }
        return 0;
    case WM_APP:
        refresh_window();
        return 0;
    case WM_CLOSE:
        ShowWindow(w, SW_HIDE);
        return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

static DWORD WINAPI window_thread(LPVOID unused)
{
    WNDCLASSA wc;
    MSG msg;
    HFONT font;
    HDC dc = GetDC(NULL);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96, i, y;
    RECT rc;
#define S(v) MulDiv((v), dpi, 96)
    if (dc) ReleaseDC(NULL, dc);
    font = CreateFontA(-MulDiv(9, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
    y = S(12);
    (void)unused;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "RF4MPOptions";
    RegisterClassA(&wc);
    rc.left = rc.top = 0; rc.right = S(500); rc.bottom = S(12 + 28 * OPT_COUNT + 8 + 40);
    AdjustWindowRectEx(&rc, WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    s_wnd = CreateWindowExA(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, wc.lpszClassName, "Multiplayer options (F9)",
                            WS_CAPTION | WS_SYSMENU, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                            NULL, NULL, wc.hInstance, NULL);
    for (i = 0; i < OPT_COUNT; i++) {
        if (i > 0 && s_desc[i].session != s_desc[i - 1].session) y += S(8);
        s_box[i] = CreateWindowA("BUTTON", s_desc[i].label, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                 S(14), y, S(476), S(24), s_wnd, (HMENU)(INT_PTR)(100 + i), wc.hInstance, NULL);
        SendMessageA(s_box[i], WM_SETFONT, (WPARAM)font, TRUE);
        y += S(28);
    }
    s_note = CreateWindowA("STATIC", s_isGuest ? "Greyed options are set by the host." : "Your choices are sent to every player.",
                           WS_CHILD | WS_VISIBLE, S(14), y + S(6), S(476), S(22), s_wnd, NULL, wc.hInstance, NULL);
#undef S
    SendMessageA(s_note, WM_SETFONT, (WPARAM)font, TRUE);
    refresh_window();
    ShowWindow(s_wnd, SW_SHOWNOACTIVATE);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}

void options_toggle_window(void)
{
    if (!s_thread) { s_thread = CreateThread(NULL, 0, window_thread, NULL, 0, NULL); return; }
    if (s_wnd) ShowWindow(s_wnd, IsWindowVisible(s_wnd) ? SW_HIDE : SW_SHOWNOACTIVATE);
}
