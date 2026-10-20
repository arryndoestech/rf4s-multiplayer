/* rf4mp.exe - starts RF4S.exe with the multiplayer mod, without replacing any game file.
 *
 * RF4S.exe imports emotedriver.dll. The launcher starts RF4S.exe suspended (before the loader has
 * mapped any DLL), renames that import to "rf4mpdriver.dll" (same length) in the new process's
 * memory only, and resumes it. The loader then maps rf4mpdriver.dll (the mod, proxy.c), which forwards
 * every export to the untouched emotedriver.dll. Starting RF4S.exe directly gives the plain game.
 *
 *   rf4mp.exe [--game <folder>] [--ignore-version] [arguments for RF4S.exe]
 * Without --game, RF4S.exe is looked for next to rf4mp.exe. --ignore-version sets RF4MP_IGNORE_VERSION=1
 * for the game (join even with a different mod build, version.c); RF4S.exe does not get the flag. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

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

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show)
{
    wchar_t dir[MAX_PATH], exe[MAX_PATH], dll[MAX_PATH], cmd[32768], *rest = args, *slash;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD err;
    typedef char same_length[(sizeof FROM_NAME == sizeof TO_NAME) ? 1 : -1];
    (void)inst; (void)prev; (void)show;

    GetModuleFileNameW(NULL, dir, MAX_PATH);
    if ((slash = wcsrchr(dir, L'\\'))) *slash = 0;
    for (;;) {   /* launcher options, in any order, ahead of the game's own arguments */
        while (*rest == L' ') rest++;
        if (!wcsncmp(rest, L"--ignore-version", 16) && (rest[16] == 0 || rest[16] == L' ')) {
            SetEnvironmentVariableW(L"RF4MP_IGNORE_VERSION", L"1");   /* inherited by RF4S.exe (the mod reads it) */
            rest += 16;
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
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
