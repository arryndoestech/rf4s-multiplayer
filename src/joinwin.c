/* joinwin.c - a small status window while a guest joins at startup.
 *
 * The guest connects and downloads the host's save folder and shared files after the game's first
 * MageEngine_GetStoragePath call, before the game has a window (DESIGN.md §3 Join), and checks the host's scripts during the
 * boot preload (scriptsync.c), so the in-game status line cannot show these phases. One window runs
 * on its own thread for the whole process and is only shown and hidden (posted messages), so it
 * stays responsive while the game thread waits on the network, and a hide always lands even when the
 * game thread is busy. It never takes activation (WS_EX_NOACTIVATE): activating it would send the
 * game's window a message its blocked thread cannot answer. Its X button quits the game.
 *
 * (The first version made a window per phase and destroyed it through a global handle; a phase that
 * outlived its 2 s close wait left an orphan window on screen for the rest of the game, 2026-10-20.) */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "joinwin.h"

void mp_log(const char *fmt, ...);

#define WM_JW_SHOW (WM_APP + 1)
#define WM_JW_HIDE (WM_APP + 2)

static CRITICAL_SECTION s_lock;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static char   s_text[200];
static HANDLE s_ready;
static HWND   s_wnd;                  /* written once by the window thread, before s_ready */
static DWORD  s_since;
static volatile LONG s_started, s_shown;

static BOOL CALLBACK init_lock(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&s_lock); return TRUE; }

static void refresh(HWND w)
{
    char line[260];
    EnterCriticalSection(&s_lock);
    snprintf(line, sizeof line, "%s  (%lus)", s_text, (unsigned long)((GetTickCount() - s_since) / 1000));
    LeaveCriticalSection(&s_lock);
    SetDlgItemTextA(w, 1, line);
}

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_TIMER:   refresh(w); return 0;
    case WM_JW_SHOW: refresh(w); SetWindowPos(w, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW); return 0;
    case WM_JW_HIDE: ShowWindow(w, SW_HIDE); return 0;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_CLOSE:   /* the X quits the game: nothing is loaded or saved yet, so end at once */
        mp_log("join window closed by the player; quitting");
        TerminateProcess(GetCurrentProcess(), 0);
        return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}

static DWORD WINAPI window_thread(LPVOID unused)
{
    WNDCLASSA wc;
    MSG msg;
    HWND text, hint;
    HDC dc = GetDC(NULL);
    int dpi = dc ? GetDeviceCaps(dc, LOGPIXELSY) : 96, w, h;
    HFONT font;
    (void)unused;
    if (dc) ReleaseDC(NULL, dc);
    w = MulDiv(460, dpi, 96); h = MulDiv(120, dpi, 96);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "RF4MPJoin";
    RegisterClassA(&wc);
    s_wnd = CreateWindowExA(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName,
                            "Rune Factory 4 Special - multiplayer", WS_CAPTION | WS_SYSMENU,
                            (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2,
                            w, h, NULL, NULL, wc.hInstance, NULL);
    font = CreateFontA(-MulDiv(10, dpi, 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
    text = CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE | SS_CENTER, MulDiv(12, dpi, 96), MulDiv(16, dpi, 96),
                         w - MulDiv(30, dpi, 96), MulDiv(40, dpi, 96), s_wnd, (HMENU)1, wc.hInstance, NULL);
    SendMessageA(text, WM_SETFONT, (WPARAM)font, TRUE);
    hint = CreateWindowA("STATIC", "Close this window to quit the game.", WS_CHILD | WS_VISIBLE | SS_CENTER,
                         MulDiv(12, dpi, 96), MulDiv(58, dpi, 96), w - MulDiv(30, dpi, 96), MulDiv(20, dpi, 96),
                         s_wnd, (HMENU)2, wc.hInstance, NULL);
    SendMessageA(hint, WM_SETFONT, (WPARAM)font, TRUE);
    if (s_wnd) SetTimer(s_wnd, 1, 250, NULL);
    SetEvent(s_ready);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    return 0;
}

void joinwin_set(const char *text)
{
    InitOnceExecuteOnce(&s_once, init_lock, NULL, NULL);
    EnterCriticalSection(&s_lock);
    strncpy(s_text, text, sizeof s_text - 1);
    s_text[sizeof s_text - 1] = 0;
    LeaveCriticalSection(&s_lock);
}

void joinwin_open(const char *text)
{
    joinwin_set(text);
    if (!InterlockedExchange(&s_started, 1)) {
        HANDLE t;
        s_ready = CreateEventA(NULL, TRUE, FALSE, NULL);
        t = CreateThread(NULL, 0, window_thread, NULL, 0, NULL);
        if (t) { WaitForSingleObject(s_ready, 2000); CloseHandle(t); }
    }
    if (!s_wnd) return;
    if (!InterlockedExchange(&s_shown, 1)) s_since = GetTickCount();
    PostMessageA(s_wnd, WM_JW_SHOW, 0, 0);
}

void joinwin_close(void)
{
    InterlockedExchange(&s_shown, 0);
    if (s_wnd) PostMessageA(s_wnd, WM_JW_HIDE, 0, 0);
}
