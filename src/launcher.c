/* rf4mp.exe - starts RF4S.exe with the multiplayer mod, without replacing any game file.
 *
 * RF4S.exe imports emotedriver.dll. The launcher starts RF4S.exe suspended (before the loader has
 * mapped any DLL), renames that import to "rf4mpdriver.dll" (same length) in the new process's
 * memory only, and resumes it. The loader then maps rf4mpdriver.dll (the mod, proxy.c), which forwards
 * every export to the untouched emotedriver.dll. Starting RF4S.exe directly gives the plain game.
 *
 *   rf4mp.exe [--game <folder>] [--ignore-version] [--no-launcher] [--suspended] [arguments for RF4S.exe]
 *   rf4mp.exe [--game <folder>] --install-direct-start | --remove-direct-start
 * The last two switch the direct start on or off and exit (direct_start below): the mod then also loads
 * when something else starts RF4S.exe (the Archipelago client, Steam's Play button).
 * Without --game, RF4S.exe is looked for next to rf4mp.exe. --ignore-version sets RF4MP_IGNORE_VERSION=1
 * for the game (join even with a different mod build, version.c); RF4S.exe does not get the flag.
 * --suspended (for tools such as an Archipelago client that patch the game before it runs) leaves RF4S.exe
 * suspended after the import is renamed, before any DLL is mapped, so the mod's DllMain has not run yet:
 * see hand_over below for how the tool finds it and lets it run.
 *
 * First it shows the launcher window (launcherui.c: solo / host / join, written into rf4mp.ini), unless
 * --no-launcher is given or RF4MP_MODE is set (the .bat files set it): those starts run as before.
 *
 * Then it waits (no window) until the game ends. When RF4S.exe died of an exception and the mod wrote
 * no crash report for it (a fast fail such as a stack-cookie check, which bypasses every exception
 * filter, or a crash the in-game report could not handle), it writes rf4mp\crashes\exit_<time>.txt
 * with the exit code, so the next start's toast and the bug report still know (DESIGN.md section 16b). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <stdint.h>
#include "report_core.h"
#include "launcher_cfg.h"
#include "launcherui.h"
#include "version.h"

#define FROM_NAME "emotedriver.dll"
#define TO_NAME   "rf4mpdriver.dll"   /* must have the same length as FROM_NAME */

typedef LONG (WINAPI *NtQipFn)(HANDLE, int, void *, ULONG, ULONG *);
typedef struct { void *r1; void *peb; ULONG_PTR r2[2]; ULONG_PTR pid; void *r3; } ProcBasicInfo;

static void fail(const wchar_t *what, DWORD err)
{
    wchar_t msg[512];
    _snwprintf(msg, 511, L"%s\n\n(error %lu)", what, err);
    msg[511] = 0;
    MessageBoxW(NULL, msg, L"RF4S multiplayer launcher", MB_OK | MB_ICONERROR);
}

static int rd(HANDLE p, ULONG_PTR addr, void *buf, SIZE_T n)
{
    SIZE_T got = 0;
    return ReadProcessMemory(p, (void *)addr, buf, n, &got) && got == n;
}

/* Rename the import in the suspended process. Returns 0 on success, else a Win32 error (or -1). */
static DWORD patch_import(HANDLE p)
{
    NtQipFn qip = (NtQipFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
    ProcBasicInfo pbi;
    ULONG_PTR base;
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS64 nt;
    IMAGE_IMPORT_DESCRIPTOR d;
    ULONG len = 0;
    DWORD i;
    if (!qip || qip(p, 0, &pbi, sizeof pbi, &len) < 0) return (DWORD)-1;
    if (!rd(p, (ULONG_PTR)pbi.peb + 0x10, &base, sizeof base)) return GetLastError();   /* PEB.ImageBaseAddress */
    if (!rd(p, base, &dos, sizeof dos) || !rd(p, base + dos.e_lfanew, &nt, sizeof nt)) return GetLastError();
    if (nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return (DWORD)-1;
    for (i = 0;; i++) {
        ULONG_PTR da = base + nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress + i * sizeof d;
        char name[sizeof FROM_NAME];
        if (!rd(p, da, &d, sizeof d)) return GetLastError();
        if (!d.Name) return ERROR_NOT_FOUND;   /* end of the import list: no emotedriver.dll */
        if (!rd(p, base + d.Name, name, sizeof name)) continue;
        name[sizeof name - 1] = 0;
        if (!_stricmp(name, FROM_NAME)) {
            DWORD old;
            SIZE_T put = 0;
            void *at = (void *)(base + d.Name);
            if (!VirtualProtectEx(p, at, sizeof TO_NAME, PAGE_READWRITE, &old)) return GetLastError();
            if (!WriteProcessMemory(p, at, TO_NAME, sizeof TO_NAME, &put) || put != sizeof TO_NAME) return GetLastError();
            VirtualProtectEx(p, at, sizeof TO_NAME, old, &old);
            return 0;
        }
    }
}

/* A crash_*.txt the mod wrote since `since` (the game's start) in dir\rf4mp\crashes? */
static int fresh_report(const wchar_t *dir, const FILETIME *since)
{
    wchar_t pat[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    int found = 0;
    _snwprintf(pat, MAX_PATH - 1, L"%s\\rf4mp\\crashes\\crash_*.txt", dir);
    pat[MAX_PATH - 1] = 0;
    if ((f = FindFirstFileW(pat, &fd)) == INVALID_HANDLE_VALUE) return 0;
    do found |= CompareFileTime(&fd.ftLastWriteTime, since) >= 0; while (!found && FindNextFileW(f, &fd));
    FindClose(f);
    return found;
}

/* The game ended with an exception code and no report: a short note, and its name in unseen.txt. */
static void note_exit(const wchar_t *dir, DWORD code, ULONGLONG ranMs)
{
    wchar_t path[MAX_PATH];
    char stamp[32], text[512], name[64];
    const char *nm = rc_exception_name(code);
    SYSTEMTIME t;
    HANDLE h;
    DWORD put;
    int n;
    GetLocalTime(&t);
    rc_stamp(stamp, sizeof stamp, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    snprintf(name, sizeof name, "exit_%s", stamp);
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp", dir); path[MAX_PATH - 1] = 0; CreateDirectoryW(path, NULL);
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp\\crashes", dir); path[MAX_PATH - 1] = 0; CreateDirectoryW(path, NULL);
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp\\crashes\\%S.txt", dir, name); path[MAX_PATH - 1] = 0;
    n = snprintf(text, sizeof text,
                 "RF4S.exe ended with exit code %08lX%s%s%s at %04d-%02d-%02d %02d:%02d:%02d after %llu s.\r\n"
                 "The mod wrote no crash report for it (a fast fail bypasses the crash handler).\r\n"
                 "Send this file together with the logs (F9 > Bug report, or the rf4mp\\logs folder).\r\n",
                 code, nm[0] ? " (" : "", nm, nm[0] ? ")" : "", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                 (unsigned long long)(ranMs / 1000));
    if ((h = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)) != INVALID_HANDLE_VALUE) {
        WriteFile(h, text, (DWORD)n, &put, NULL);
        CloseHandle(h);
    }
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp\\crashes\\unseen.txt", dir); path[MAX_PATH - 1] = 0;
    if ((h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)) != INVALID_HANDLE_VALUE) {
        n = snprintf(text, sizeof text, "%s\r\n", name);
        WriteFile(h, text, (DWORD)n, &put, NULL);
        CloseHandle(h);
    }
}

/* rf4mp.ini with the defaults (src\rf4mp_default.ini, built in by launcher.rc) when the game folder has
 * none. The release zip ships no rf4mp.ini, so unpacking an update over the game folder never replaces a
 * player's own (their settings, and guest_id: losing it made the host treat them as a new player). */
static void ensure_ini(const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    char buf[4096];
    const char *src;
    HRSRC r;
    HGLOBAL g;
    HANDLE h;
    DWORD n, i, k = 0, put;
    _snwprintf(path, MAX_PATH - 1, L"%s\\rf4mp.ini", dir);
    path[MAX_PATH - 1] = 0;
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) return;
    if (!(r = FindResourceW(NULL, MAKEINTRESOURCEW(1), (LPCWSTR)RT_RCDATA)) || !(g = LoadResource(NULL, r))) return;
    src = (const char *)LockResource(g);
    n = SizeofResource(NULL, r);
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);   /* never replaces one */
    if (h == INVALID_HANDLE_VALUE) return;
    for (i = 0; i < n; i++) {   /* CRLF whatever the checkout's line endings were */
        if (src[i] == '\n' && (i == 0 || src[i - 1] != '\r')) buf[k++] = '\r';
        buf[k++] = src[i];
        if (k >= sizeof buf - 2) { WriteFile(h, buf, k, &put, NULL); k = 0; }
    }
    if (k) WriteFile(h, buf, k, &put, NULL);
    CloseHandle(h);
}

/* ------------------------------------------------------------------ direct start (directstart.c)
 * On: the game's emotedriver.dll is renamed emotedriver_game.dll and the stub (resource 2) is written in
 * its place. Off: the stub is deleted and the game's DLL renamed back. A Steam file check or a game update
 * may put the game's own emotedriver.dll back over the stub: "on" then takes that one as the game's
 * (replacing the older copy), "off" deletes the leftover copy. Every start of rf4mp.exe also refreshes an
 * installed stub that differs from its own (a mod update). */
#define DS_MARKER "RF4MP-DIRECT-START-STUB-"

static int file_has_marker(const wchar_t *path)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    static char buf[1 << 20];
    DWORD got = 0, i, n = sizeof DS_MARKER - 1;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ReadFile(h, buf, sizeof buf, &got, NULL);   /* the stub is a few KB; the game's DLL is never the stub */
    CloseHandle(h);
    for (i = 0; i + n <= got; i++) if (!memcmp(buf + i, DS_MARKER, n)) return 1;
    return 0;
}

static const void *stub_bytes(DWORD *n)
{
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(2), (LPCWSTR)RT_RCDATA);
    HGLOBAL g = r ? LoadResource(NULL, r) : NULL;
    *n = r ? SizeofResource(NULL, r) : 0;
    return g ? LockResource(g) : NULL;
}

static int write_stub(const wchar_t *path)
{
    DWORD n, put = 0;
    const void *b = stub_bytes(&n);
    HANDLE h;
    if (!b || !n) { SetLastError(ERROR_RESOURCE_DATA_NOT_FOUND); return 0; }
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    WriteFile(h, b, n, &put, NULL);
    CloseHandle(h);
    return put == n;
}

/* an installed stub that differs from this build's: write this one (quietly; a read-only folder keeps it) */
static void refresh_stub(const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    DWORD n, got = 0;
    const void *b = stub_bytes(&n);
    static char cur[1 << 16];
    HANDLE h;
    _snwprintf(path, MAX_PATH - 1, L"%s\\emotedriver.dll", dir);
    path[MAX_PATH - 1] = 0;
    if (!b || n > sizeof cur || !file_has_marker(path)) return;
    if ((h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL)) == INVALID_HANDLE_VALUE) return;
    ReadFile(h, cur, sizeof cur, &got, NULL);
    CloseHandle(h);
    if (got != n || memcmp(cur, b, n)) write_stub(path);
}

static int direct_start(const wchar_t *dir, int on)
{
    wchar_t dll[MAX_PATH], game[MAX_PATH], msg[512];
    int haveDll, haveGame, stub;
    _snwprintf(dll, MAX_PATH - 1, L"%s\\emotedriver.dll", dir);
    _snwprintf(game, MAX_PATH - 1, L"%s\\emotedriver_game.dll", dir);
    dll[MAX_PATH - 1] = game[MAX_PATH - 1] = 0;
    haveDll = GetFileAttributesW(dll) != INVALID_FILE_ATTRIBUTES;
    haveGame = GetFileAttributesW(game) != INVALID_FILE_ATTRIBUTES;
    stub = haveDll && file_has_marker(dll);
    if (on) {
        if (haveDll && !stub) {   /* the game's own (first install, or put back by Steam / an update) */
            if (!MoveFileExW(dll, game, MOVEFILE_REPLACE_EXISTING)) {
                fail(L"Could not rename the game's emotedriver.dll to emotedriver_game.dll (is the game running, or does the folder need administrator rights?).", GetLastError());
                return 1;
            }
        } else if (!haveGame) {
            fail(L"The game's own emotedriver.dll is missing (neither emotedriver.dll nor emotedriver_game.dll is the game's). Let Steam verify the game files, then try again.", ERROR_FILE_NOT_FOUND);
            return 1;
        }
        if (!write_stub(dll)) {
            DWORD e = GetLastError();
            if (!stub) MoveFileExW(game, dll, MOVEFILE_REPLACE_EXISTING);   /* put the game's back */
            fail(L"Could not write the direct-start emotedriver.dll.", e);
            return 1;
        }
        MessageBoxW(NULL, L"Direct start is on: the mod now also loads when RF4S.exe is started directly (the Archipelago client, Steam's Play button), with rf4mp.ini as it is.\n\n"
                    L"The game's own emotedriver.dll is now emotedriver_game.dll. Turn it off with rf4mp.exe --remove-direct-start before removing the mod.",
                    L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    if (!haveGame) {
        MessageBoxW(NULL, stub ? L"Direct start: emotedriver_game.dll (the game's own) is missing; let Steam verify the game files to get emotedriver.dll back."
                               : L"Direct start is not installed; nothing changed.", L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION);
        return stub ? 1 : 0;
    }
    if (haveDll && !stub) {   /* Steam put the game's own back already: only the old copy is left */
        if (!DeleteFileW(game)) { fail(L"Could not delete emotedriver_game.dll.", GetLastError()); return 1; }
    } else if (!MoveFileExW(game, dll, MOVEFILE_REPLACE_EXISTING)) {
        fail(L"Could not rename emotedriver_game.dll back to emotedriver.dll (is the game running, or does the folder need administrator rights?).", GetLastError());
        return 1;
    }
    _snwprintf(msg, 511, L"Direct start is off: emotedriver.dll is the game's own again; RF4S.exe started directly is the unmodded game.");
    msg[511] = 0;
    MessageBoxW(NULL, msg, L"RF4S multiplayer", MB_OK | MB_ICONINFORMATION);
    return 0;
}

/* --suspended: RF4S.exe stays suspended until the tool lets it run, either by resuming its main thread itself
 * (ResumeThread on the tid, or NtResumeProcess / psutil's Process.resume() on the pid) or by setting the event
 * "Local\rf4mp-resume-<RF4S.exe pid>", on which this launcher resumes it. The tool learns the ids from one
 * line on rf4mp.exe's standard output (when its parent gave it one, e.g. a subprocess pipe), flushed and
 * closed at once: "rf4mp: suspended pid=<pid> tid=<tid> event=Local\rf4mp-resume-<pid>"; without that
 * pipe it finds RF4S.exe by name. The launcher then waits for the game as usual (crash notes still work).
 * Nothing resumes it on its own: a game nobody lets run stays suspended until it is ended. */
static void hand_over(const PROCESS_INFORMATION *pi)
{
    wchar_t name[64];
    char line[160];
    HANDLE ev, out = GetStdHandle(STD_OUTPUT_HANDLE), w[2];
    DWORD put;
    int n;
    _snwprintf(name, 63, L"Local\\rf4mp-resume-%lu", pi->dwProcessId);
    name[63] = 0;
    ev = CreateEventW(NULL, TRUE, FALSE, name);
    n = snprintf(line, sizeof line, "rf4mp: suspended pid=%lu tid=%lu event=Local\\rf4mp-resume-%lu\r\n",
                 pi->dwProcessId, pi->dwThreadId, pi->dwProcessId);
    if (out && out != INVALID_HANDLE_VALUE) {
        WriteFile(out, line, (DWORD)n, &put, NULL);
        FlushFileBuffers(out);
        CloseHandle(out);   /* a tool reading to the end of the pipe gets it now, not when the game ends */
    }
    if (!ev) return;
    w[0] = ev;
    w[1] = pi->hProcess;
    if (WaitForMultipleObjects(2, w, FALSE, INFINITE) == WAIT_OBJECT_0)
        ResumeThread(pi->hThread);   /* also harmless when the tool resumed it already (count stays 0) */
    CloseHandle(ev);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show)
{
    wchar_t dir[MAX_PATH], exeDir[MAX_PATH], exe[MAX_PATH], dll[MAX_PATH], cmd[32768], envMode[16], *rest = args, *slash;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD err, code = 0;
    FILETIME started;
    ULONGLONG t0;
    int noLauncher = 0, suspended = 0, direct = -1;
    typedef char same_length[(sizeof FROM_NAME == sizeof TO_NAME) ? 1 : -1];
    (void)inst; (void)prev; (void)show;

    GetModuleFileNameW(NULL, dir, MAX_PATH);
    if ((slash = wcsrchr(dir, L'\\'))) *slash = 0;
    memcpy(exeDir, dir, sizeof exeDir);
    for (;;) {   /* launcher options, in any order, ahead of the game's own arguments */
        while (*rest == L' ') rest++;
        if (!wcsncmp(rest, L"--ignore-version", 16) && (rest[16] == 0 || rest[16] == L' ')) {
            SetEnvironmentVariableW(L"RF4MP_IGNORE_VERSION", L"1");   /* inherited by RF4S.exe (the mod reads it) */
            rest += 16;
        } else if (!wcsncmp(rest, L"--no-launcher", 13) && (rest[13] == 0 || rest[13] == L' ')) {
            noLauncher = 1;   /* start with rf4mp.ini / RF4MP_* as they are, no window */
            rest += 13;
        } else if (!wcsncmp(rest, L"--install-direct-start", 22) && (rest[22] == 0 || rest[22] == L' ')) {
            direct = 1;
            rest += 22;
        } else if (!wcsncmp(rest, L"--remove-direct-start", 21) && (rest[21] == 0 || rest[21] == L' ')) {
            direct = 0;
            rest += 21;
        } else if (!wcsncmp(rest, L"--suspended", 11) && (rest[11] == 0 || rest[11] == L' ')) {
            suspended = 1;   /* hand_over: a tool resumes the game */
            rest += 11;
        } else if (!wcsncmp(rest, L"--game ", 7)) {   /* --game <folder> or --game "<folder with spaces>" */
            wchar_t *s = rest + 7, *e;
            while (*s == L' ') s++;
            if (*s == L'"') { s++; e = wcschr(s, L'"'); } else e = wcschr(s, L' ');
            if (!e) e = s + wcslen(s);
            _snwprintf(dir, MAX_PATH - 1, L"%.*s", (int)(e - s), s);
            dir[MAX_PATH - 1] = 0;
            rest = *e == L'"' ? e + 1 : e;
        } else break;
    }
    _snwprintf(exe, MAX_PATH - 1, L"%s\\RF4S.exe", dir);
    _snwprintf(dll, MAX_PATH - 1, L"%s\\rf4mpdriver.dll", dir);
    exe[MAX_PATH - 1] = dll[MAX_PATH - 1] = 0;
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) { fail(L"RF4S.exe was not found next to rf4mp.exe (use --game <folder>).", GetLastError()); return 1; }
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) { fail(L"rf4mpdriver.dll is missing from the game folder (run install.py).", GetLastError()); return 1; }
    if (direct >= 0) return direct_start(dir, direct);
    ensure_ini(dir);
    refresh_stub(dir);
    envMode[0] = 0;   /* RF4MP_MODE set and not empty (mp.c reads an empty one as unset) = no window */
    if (GetEnvironmentVariableW(L"RF4MP_MODE", envMode, 16) >= 16) wcscpy(envMode, L"long");
    if (lc_window_wanted(noLauncher, envMode)) {
        version_init(NULL, dll);   /* the build label for the title (the DLL's hash when built without git) */
        if (!launcherui_run(dir, exeDir, version_label())) return 0;   /* Quit: nothing started */
    }

    _snwprintf(cmd, 32767, L"\"%s\" %s", exe, rest);
    cmd[32767] = 0;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, dir, &si, &pi)) {
        fail(L"RF4S.exe could not be started.", GetLastError());
        return 1;
    }
    if ((err = patch_import(pi.hProcess)) != 0) {
        TerminateProcess(pi.hProcess, 1);
        fail(L"Could not load the mod into RF4S.exe (unexpected game version?).", err);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return 1;
    }
    GetSystemTimeAsFileTime(&started);
    t0 = GetTickCount64();
    if (suspended) hand_over(&pi);
    else ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);   /* the game's whole run */
    if (GetExitCodeProcess(pi.hProcess, &code) && rc_exit_is_crash(code)) {
        Sleep(500);   /* a report the mod is still closing */
        if (!fresh_report(dir, &started)) note_exit(dir, code, GetTickCount64() - t0);
    }
    CloseHandle(pi.hProcess);
    return 0;
}
