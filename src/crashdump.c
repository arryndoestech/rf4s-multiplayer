/* crashdump.c - crash reports; see crashdump.h and DESIGN.md section 16b.
 *
 * Inside a crashing process nothing may wait on a lock another thread could hold. So the report
 * code takes no CRT file lock (CreateFile / WriteFile only), allocates nothing (static buffers),
 * names modules from the memory map and the PE export directory (no loader lock), and does not
 * call mp_log (its critical section may be held by the faulting thread); it appends its one line to
 * the log file through a handle of its own. mp_log flushes every line, so the log on disk is
 * already complete up to the crash. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "hud.h"
#include "version.h"
#include "crashdump.h"
#include "report_core.h"

int mp_status(char *buf, int n);   /* mp.c: the F9 panel's session line (reads only) */
int mp_world_ready(void);          /* mp.c */

#define TAIL_LINES 200
#define TAIL_BYTES (64 * 1024)

typedef BOOL (WINAPI *MiniDumpWriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
                                           PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

static char      s_dir[MAX_PATH], s_role[16], s_logPath[MAX_PATH], s_crashDir[MAX_PATH], s_system[128];
static uintptr_t s_exeBase, s_exeEnd, s_modBase, s_modEnd;
static DWORD     s_mainTid, s_writerTid, s_exeStamp;
static ULONGLONG s_startTick;
static HANDLE    s_go, s_done;
static MiniDumpWriteDumpFn s_miniDump;
static LPTOP_LEVEL_EXCEPTION_FILTER volatile s_prev;   /* the filter ours replaced (chained) */
static volatile LONG  s_claimed, s_writerUp;   /* s_writerUp: the writer thread runs (not before DllMain returned) */
static volatile DWORD s_inFilterTid, s_crashTid;
static EXCEPTION_POINTERS *volatile s_ep;

/* the crashed-last-time toast and the test crash (game thread) */
static char      s_unseen[MAX_PATH];
static int       s_unseenStage;
static ULONGLONG s_testCrashAt;

const char *crashdump_game_dir(void) { return s_dir; }
const char *crashdump_role(void)     { return s_role; }
const char *crashdump_system(void)   { return s_system; }

/* ------------------------------------------------------------------ text buffer (no heap) */

static char s_buf[128 * 1024];
static int  s_len;

static void ap(const char *fmt, ...)
{
    va_list a;
    int n;
    if (s_len >= (int)sizeof s_buf - 1) return;
    va_start(a, fmt);
    n = _vsnprintf(s_buf + s_len, sizeof s_buf - 1 - (size_t)s_len, fmt, a);
    va_end(a);
    s_len = n < 0 ? (int)sizeof s_buf - 1 : s_len + n;
    s_buf[s_len] = 0;
}

/* ------------------------------------------------------------------ modules, lock-free */

/* The DLL's own name from its export directory, read under a guard. */
static int export_name(uintptr_t base, char *out, int n)
{
    int ok = 0;
    __try {
        IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
        IMAGE_NT_HEADERS *nt;
        DWORD rva, size;
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        nt = (IMAGE_NT_HEADERS *)(base + (uintptr_t)dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        size = nt->OptionalHeader.SizeOfImage;
        rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
        if (rva && rva < size) {
            DWORD nameRva = ((IMAGE_EXPORT_DIRECTORY *)(base + rva))->Name;
            if (nameRva && nameRva < size) {
                const char *s = (const char *)(base + nameRva);
                int i;
                for (i = 0; i < n - 1 && s[i] >= 0x20 && s[i] < 0x7F; i++) out[i] = s[i];
                out[i] = 0;
                ok = i > 0;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    return ok;
}

/* "RF4S.exe+0x1A2B3C", "rf4mpdriver.dll+0x1234", "KERNELBASE.dll+0x5678", "code+0x40 (no module, base X)" */
static void where(uintptr_t a, char *out, int n)
{
    MEMORY_BASIC_INFORMATION mbi;
    char name[64];
    if (a >= s_exeBase && a < s_exeEnd) { snprintf(out, (size_t)n, "RF4S.exe+0x%llX", (unsigned long long)(a - s_exeBase)); return; }
    if (a >= s_modBase && a < s_modEnd) { snprintf(out, (size_t)n, "rf4mpdriver.dll+0x%llX", (unsigned long long)(a - s_modBase)); return; }
    if (a && VirtualQuery((void *)a, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
        uintptr_t base = (uintptr_t)mbi.AllocationBase;
        if (mbi.Type == MEM_IMAGE) {
            if (!export_name(base, name, sizeof name)) snprintf(name, sizeof name, "module@%llX", (unsigned long long)base);
            snprintf(out, (size_t)n, "%s+0x%llX", name, (unsigned long long)(a - base));
            return;
        }
        if (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) {
            snprintf(out, (size_t)n, "code+0x%llX (no module, block %llX: a hook thunk?)", (unsigned long long)(a - base), (unsigned long long)base);
            return;
        }
    }
    snprintf(out, (size_t)n, "%016llX", (unsigned long long)a);
}

static int is_code(uintptr_t a)   /* in a module's executable pages (for the stack scan) */
{
    MEMORY_BASIC_INFORMATION mbi;
    if (a < 0x10000 || !VirtualQuery((void *)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || mbi.Type != MEM_IMAGE) return 0;
    return (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

static int readable(uintptr_t a, size_t n)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery((void *)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
    return a + n <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}

/* ------------------------------------------------------------------ the report */

static void reg(const char *name, DWORD64 v)
{
    char w[160];
    w[0] = 0;
    if ((v >= s_exeBase && v < s_exeEnd) || (v >= s_modBase && v < s_modEnd)) where((uintptr_t)v, w, sizeof w);
    ap("  %-4s %016llX%s%s\r\n", name, (unsigned long long)v, w[0] ? "  " : "", w);
}

static void stack_walk(const CONTEXT *start)
{
    CONTEXT c = *start;
    char w[160];
    int i;
    ap("\r\nStack (unwound from the exception context):\r\n");
    for (i = 0; i < 48; i++) {
        DWORD64 pc = c.Rip, sp = c.Rsp, img = 0;
        PRUNTIME_FUNCTION f;
        if (!pc) break;
        where((uintptr_t)pc, w, sizeof w);
        ap("  #%-2d %s  (rsp %llX)\r\n", i, w, (unsigned long long)sp);
        f = RtlLookupFunctionEntry(pc, &img, NULL);
        __try {
            if (f) {
                void *hd = NULL;
                DWORD64 est = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, pc, f, &c, &hd, &est, NULL);
            } else {   /* a leaf, or code without unwind data (a thunk): the return address is on top */
                if (!readable((uintptr_t)c.Rsp, 8)) { ap("  (stack not readable at %llX)\r\n", (unsigned long long)c.Rsp); break; }
                c.Rip = *(DWORD64 *)c.Rsp;
                c.Rsp += 8;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { ap("  (the unwind faulted; stopped)\r\n"); break; }
        if (c.Rsp <= sp && c.Rip == pc) break;   /* no progress */
        if (c.Rsp < sp) { ap("  (the stack pointer went down; stopped)\r\n"); break; }
    }
    /* the unwind can stop early (code without unwind data, a smashed frame): every value on the
     * stack that points into a module's code is a candidate return address */
    ap("\r\nCode addresses on the stack (raw scan from rsp, may include stale values):\r\n");
    {
        uintptr_t p = (uintptr_t)start->Rsp & ~(uintptr_t)7;
        int k, found = 0;
        for (k = 0; k < 2048 && found < 40; k++, p += 8) {
            uintptr_t v;
            if ((k & 511) == 0 || (p & 0xFFF) == 0) if (!readable(p, 8)) break;
            __try { v = *(uintptr_t *)p; } __except (EXCEPTION_EXECUTE_HANDLER) { break; }
            if (!is_code(v)) continue;
            where(v, w, sizeof w);
            ap("  [rsp+%04X] %s\r\n", (unsigned)(k * 8), w);
            found++;
        }
        if (!found) ap("  (none)\r\n");
    }
}

static void session_info(void)
{
    char line[512];
    int i;
    ap("\r\nSession:\r\n");
    __try {
        if (strcmp(s_role, "solo") && mp_status(line, sizeof line) >= 0) ap("  %s\r\n", line);
        else ap("  mode=off (multiplayer off)\r\n");
    } __except (EXCEPTION_EXECUTE_HANDLER) { ap("  (session line unavailable)\r\n"); }
    __try {
        ap("  world loaded: %s, room %u, frame %u\r\n", mp_world_ready() ? "yes" : "no",
           (unsigned)RF4V(uint16_t, RVA_g_currentRoomId), (unsigned)mp_tick());
    } __except (EXCEPTION_EXECUTE_HANDLER) { ap("  (world state unavailable)\r\n"); }
    __try {
        for (i = 0; i < 4; i++) {
            const char *n = hud_player_name(i);
            if (n && n[0]) ap("  player %d: %.40s\r\n", i + 1, n);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

static HANDLE open_append(const char *path)
{
    HANDLE h = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    return h;
}

static void write_all(HANDLE h, const void *p, int n)
{
    DWORD put;
    if (h != INVALID_HANDLE_VALUE && n > 0) WriteFile(h, p, (DWORD)n, &put, NULL);
}

static char s_tail[TAIL_BYTES];

static void append_log_tail(HANDLE out)
{
    HANDLE h = CreateFileA(s_logPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER size, at;
    DWORD got = 0;
    static const char head[] = "\r\nLast lines of the log (rf4mp_";
    char line[160];
    int start, n;
    if (h == INVALID_HANDLE_VALUE) { n = snprintf(line, sizeof line, "\r\n(no log file %s)\r\n", s_logPath); write_all(out, line, n); return; }
    if (!GetFileSizeEx(h, &size)) size.QuadPart = 0;
    at.QuadPart = size.QuadPart > TAIL_BYTES ? size.QuadPart - TAIL_BYTES : 0;
    SetFilePointerEx(h, at, NULL, FILE_BEGIN);
    if (!ReadFile(h, s_tail, TAIL_BYTES, &got, NULL)) got = 0;
    CloseHandle(h);
    start = rc_tail_start(s_tail, (int)got, TAIL_LINES);
    write_all(out, head, (int)sizeof head - 1);
    n = snprintf(line, sizeof line, "%s.log, %d of %lld bytes):\r\n", s_role, (int)got - start, (long long)size.QuadPart);
    write_all(out, line, n);
    write_all(out, s_tail + start, (int)got - start);
}

static void write_report(void)
{
    EXCEPTION_POINTERS *ep = s_ep;
    EXCEPTION_RECORD *er = ep ? ep->ExceptionRecord : NULL;
    CONTEXT *cx = ep ? ep->ContextRecord : NULL;
    SYSTEMTIME t;
    char stamp[32], name[96], path[MAX_PATH], w[160];
    HANDLE h;
    GetLocalTime(&t);
    rc_stamp(stamp, sizeof stamp, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    snprintf(name, sizeof name, "crash_%s_%s", s_role, stamp);
    snprintf(path, sizeof path, "%s\\rf4mp", s_dir);  CreateDirectoryA(path, NULL);
    CreateDirectoryA(s_crashDir, NULL);

    s_len = 0;
    ap("RF4S multiplayer crash report\r\n=============================\r\n");
    ap("Time: %04d-%02d-%02d %02d:%02d:%02d, %llu s after the start\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
       (unsigned long long)((GetTickCount64() - s_startTick) / 1000));
    __try { ap("Mod build: %s (id %016llX, %s)\r\n", version_label(), (unsigned long long)version_id(), version_source()); }
    __except (EXCEPTION_EXECUTE_HANDLER) { ap("Mod build: unavailable\r\n"); }
    ap("Mode/log: %s (rf4mp_%s.log)\r\n", s_role, s_role);
    ap("RF4S.exe: timestamp %08lX, size %llu\r\n", s_exeStamp, (unsigned long long)(s_exeEnd - s_exeBase));
    ap("System: %s\r\n", s_system);
    ap("Thread: %lu%s\r\n", s_crashTid, s_crashTid == s_mainTid ? " (the game's main thread)" : "");
    if (er) {
        const char *nm = rc_exception_name(er->ExceptionCode);
        where((uintptr_t)er->ExceptionAddress, w, sizeof w);
        ap("\r\nException %08lX%s%s%s at %s\r\n", er->ExceptionCode, nm[0] ? " (" : "", nm, nm[0] ? ")" : "", w);
        if ((er->ExceptionCode == 0xC0000005u || er->ExceptionCode == 0xC0000006u) && er->NumberParameters >= 2)
            ap("  %s of address %016llX\r\n", rc_access_kind(er->ExceptionInformation[0]), (unsigned long long)er->ExceptionInformation[1]);
        if (er->ExceptionFlags) ap("  flags %08lX\r\n", er->ExceptionFlags);
    }
    if (cx) {
        ap("\r\nRegisters:\r\n");
        reg("rip", cx->Rip); reg("rsp", cx->Rsp); reg("rbp", cx->Rbp); reg("rax", cx->Rax); reg("rbx", cx->Rbx);
        reg("rcx", cx->Rcx); reg("rdx", cx->Rdx); reg("rsi", cx->Rsi); reg("rdi", cx->Rdi); reg("r8", cx->R8);
        reg("r9", cx->R9); reg("r10", cx->R10); reg("r11", cx->R11); reg("r12", cx->R12); reg("r13", cx->R13);
        reg("r14", cx->R14); reg("r15", cx->R15);
        ap("  eflags %08lX\r\n", cx->EFlags);
        stack_walk(cx);
    }
    session_info();
    ap("\r\nModule bases: RF4S.exe %016llX, rf4mpdriver.dll %016llX\r\n", (unsigned long long)s_exeBase, (unsigned long long)s_modBase);

    snprintf(path, sizeof path, "%s\\%s.txt", s_crashDir, name);
    h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        write_all(h, s_buf, s_len);
        append_log_tail(h);
        FlushFileBuffers(h);
        CloseHandle(h);
    }
    {   /* the next start's toast, and one line at the end of this run's log */
        char line[MAX_PATH + 160];
        int n;
        snprintf(path, sizeof path, "%s\\unseen.txt", s_crashDir);
        h = open_append(path);
        n = snprintf(line, sizeof line, "%s\r\n", name);
        write_all(h, line, n);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = open_append(s_logPath);
        n = snprintf(line, sizeof line, "[%6lu] CRASH: exception %08lX; report rf4mp\\crashes\\%s.txt\n", (unsigned long)(GetTickCount() % 1000000),
                     er ? er->ExceptionCode : 0, name);
        write_all(h, line, n);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    if (s_miniDump && ep) {   /* last: it may fail or take long (Wine) */
        MINIDUMP_EXCEPTION_INFORMATION mei;
        snprintf(path, sizeof path, "%s\\%s.dmp", s_crashDir, name);
        h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            BOOL ok;
            mei.ThreadId = s_crashTid;
            mei.ExceptionPointers = ep;
            mei.ClientPointers = FALSE;
            ok = s_miniDump(GetCurrentProcess(), GetCurrentProcessId(), h,
                            (MINIDUMP_TYPE)(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory), &mei, NULL, NULL);
            if (!ok) {   /* an older dbghelp may refuse the flags */
                SetFilePointer(h, 0, NULL, FILE_BEGIN);
                SetEndOfFile(h);
                ok = s_miniDump(GetCurrentProcess(), GetCurrentProcessId(), h, MiniDumpNormal, &mei, NULL, NULL);
            }
            CloseHandle(h);
            if (!ok) DeleteFileA(path);
        }
    }
}

/* ------------------------------------------------------------------ the filter and its thread */

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep)
{
    DWORD me = GetCurrentThreadId();
    LPTOP_LEVEL_EXCEPTION_FILTER prev;
    LONG r = EXCEPTION_CONTINUE_SEARCH;
    if (s_inFilterTid == me) return EXCEPTION_CONTINUE_SEARCH;   /* a chained filter called back into this one */
    if (InterlockedCompareExchange(&s_claimed, 1, 0) != 0) {    /* another thread is reporting: let it finish */
        if (s_done) WaitForSingleObject(s_done, 30000);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    s_inFilterTid = me;
    s_crashTid = me;
    s_ep = ep;
    /* the writer has its own stack (a stack overflow leaves little here); 30 s if it hangs (a minidump
     * under Wine). Before it runs (a crash inside DllMain, holding the loader lock) the report is written here. */
    if (s_go && s_done && s_writerUp && me != s_writerTid && SetEvent(s_go)) {
        WaitForSingleObject(s_done, 30000);
    } else {
        __try { write_report(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        if (s_done) SetEvent(s_done);
    }
    prev = s_prev;
    if (prev && prev != crash_filter) {
        __try { r = prev(ep); } __except (EXCEPTION_EXECUTE_HANDLER) { r = EXCEPTION_CONTINUE_SEARCH; }
    }
    s_inFilterTid = 0;
    if (r == EXCEPTION_CONTINUE_EXECUTION) {   /* someone fixed it up: the next one gets a report too */
        if (s_done) ResetEvent(s_done);
        InterlockedExchange(&s_claimed, 0);
    }
    return r;
}

/* Put ours back on top when something replaced it (the game's CRT does at startup, after DllMain:
 * pre_cpp_initialization +0x3F93AC calls __scrt_set_unhandled_exception_filter +0x3F9A20 at +0x3F93B0). */
static void rearm(void)
{
    LPTOP_LEVEL_EXCEPTION_FILTER old = SetUnhandledExceptionFilter(crash_filter);
    if (old != crash_filter) {
        char w[160];
        s_prev = old;
        if (old) { where((uintptr_t)old, w, sizeof w); mp_log("crash reports: the unhandled-exception filter was replaced (%s); ours is back on top and chains to it", w); }
    }
}

static DWORD WINAPI writer_main(LPVOID unused)
{
    wchar_t sys[MAX_PATH];
    HMODULE dh;
    (void)unused;
    InterlockedExchange(&s_writerUp, 1);
    /* dbghelp from the system folder, loaded here (never in DllMain, never while crashing) */
    if (GetSystemDirectoryW(sys, MAX_PATH - 16)) {
        wcscat(sys, L"\\dbghelp.dll");
        if ((dh = LoadLibraryW(sys))) s_miniDump = (MiniDumpWriteDumpFn)GetProcAddress(dh, "MiniDumpWriteDump");
    }
    mp_log("crash reports: on (%s), minidumps %s", s_crashDir, s_miniDump ? "available" : "unavailable (no dbghelp)");
    while (s_go) {
        if (WaitForSingleObject(s_go, 1000) == WAIT_OBJECT_0) {
            __try { write_report(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            SetEvent(s_done);
            continue;
        }
        if (!s_claimed) rearm();
    }
    return 0;
}

static void system_line(void)
{
    typedef LONG (WINAPI *RtlGetVersionFn)(OSVERSIONINFOW *);
    typedef const char *(CDECL *WineVerFn)(void);
    typedef void (CDECL *WineHostFn)(const char **, const char **);
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    RtlGetVersionFn gv = nt ? (RtlGetVersionFn)GetProcAddress(nt, "RtlGetVersion") : NULL;
    WineVerFn wv = nt ? (WineVerFn)GetProcAddress(nt, "wine_get_version") : NULL;
    WineHostFn wh = nt ? (WineHostFn)GetProcAddress(nt, "wine_get_host_version") : NULL;
    OSVERSIONINFOW v;
    char win[48] = "Windows ?";
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    if (gv && gv(&v) == 0) snprintf(win, sizeof win, "Windows %lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
    if (wv) {
        const char *sysname = NULL, *release = NULL;
        if (wh) wh(&sysname, &release);
        snprintf(s_system, sizeof s_system, "Wine %s on %s %s (reports %s)", wv(), sysname ? sysname : "?", release ? release : "", win);
    } else
        snprintf(s_system, sizeof s_system, "%s", win);
}

void crashdump_init(const char *gameDir, const char *role)
{
    HMODULE me = NULL;
    IMAGE_NT_HEADERS *nt;
    char env[32];
    FILE *f;
    s_startTick = GetTickCount64();
    s_mainTid = GetCurrentThreadId();   /* DllMain runs on the game's main thread */
    snprintf(s_dir, sizeof s_dir, "%s", gameDir);
    snprintf(s_role, sizeof s_role, "%s", role);
    snprintf(s_logPath, sizeof s_logPath, "%s\\rf4mp\\logs\\rf4mp_%s.log", gameDir, role);   /* mp_init made the folder */
    snprintf(s_crashDir, sizeof s_crashDir, "%s\\rf4mp\\crashes", gameDir);
    s_exeBase = (uintptr_t)GetModuleHandleA(NULL);
    nt = (IMAGE_NT_HEADERS *)(s_exeBase + (uintptr_t)((IMAGE_DOS_HEADER *)s_exeBase)->e_lfanew);
    s_exeEnd = s_exeBase + nt->OptionalHeader.SizeOfImage;
    s_exeStamp = nt->FileHeader.TimeDateStamp;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)crashdump_init, &me)) {
        s_modBase = (uintptr_t)me;
        nt = (IMAGE_NT_HEADERS *)(s_modBase + (uintptr_t)((IMAGE_DOS_HEADER *)s_modBase)->e_lfanew);
        s_modEnd = s_modBase + nt->OptionalHeader.SizeOfImage;
    }
    system_line();
    mp_log("system: %s", s_system);

    {   /* a crash the last time: rf4mp\crashes\unseen.txt names its reports */
        char path[MAX_PATH], line[MAX_PATH];
        snprintf(path, sizeof path, "%s\\unseen.txt", s_crashDir);
        if ((f = fopen(path, "r"))) {
            while (fgets(line, sizeof line, f)) {
                size_t n = strcspn(line, "\r\n");
                line[n] = 0;
                if (n) snprintf(s_unseen, sizeof s_unseen, "%s", line);   /* the newest */
            }
            fclose(f);
            if (s_unseen[0]) { mp_log("the game crashed last time: rf4mp\\crashes\\%s.txt", s_unseen); s_unseenStage = 1; }
        }
    }
    if (GetEnvironmentVariableA("RF4MP_TEST_CRASH", env, sizeof env) && atoi(env) > 0) {
        s_testCrashAt = s_startTick + (ULONGLONG)atoi(env) * 1000;
        mp_log("RF4MP_TEST_CRASH=%d: a deliberate access violation %d s after the start (game thread, swap hook)", atoi(env), atoi(env));
    }

    s_go = CreateEventA(NULL, FALSE, FALSE, NULL);
    s_done = CreateEventA(NULL, TRUE, FALSE, NULL);
    s_prev = SetUnhandledExceptionFilter(crash_filter);
    /* the thread starts running once the loader lock is free (after DllMain) */
    if (s_go && s_done) {
        HANDLE t = CreateThread(NULL, 256 * 1024, writer_main, NULL, 0, &s_writerTid);
        if (t) CloseHandle(t); else s_writerTid = 0;
    }
}

void crashdump_frame(void)
{
    static uint32_t frames;
    frames++;
    if (s_testCrashAt && GetTickCount64() >= s_testCrashAt) {
        s_testCrashAt = 0;
        mp_log("RF4MP_TEST_CRASH: access violation now");
        *(volatile int *)(uintptr_t)0x10 = 1;
    }
    /* 10 s after the first frame (the logos / the title), and again when a world has loaded */
    if (s_unseenStage == 1 && frames >= 600) {
        char path[MAX_PATH];
        hud_toast("The game crashed last time; a crash report is in rf4mp\\crashes (please send it)");
        snprintf(path, sizeof path, "%s\\unseen.txt", s_crashDir);
        DeleteFileA(path);
        s_unseenStage = 2;
    } else if (s_unseenStage == 2 && mp_world_ready()) {
        hud_toast("The game crashed last time; a crash report is in rf4mp\\crashes (please send it)");
        s_unseenStage = 0;
    }
}
