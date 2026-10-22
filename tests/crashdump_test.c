/* crashdump_test.c (DESIGN.md section 16b): crashdump.c in a real crash. The test runs itself as a
 * child process for each case; the child installs a "previous" filter (standing in for the game CRT's
 * __scrt_unhandled_exception_filter), calls crashdump_init, crashes, and that previous filter, called
 * through crashdump's chain, ends the child with exit code 0. The parent then checks the report, the
 * minidump, unseen.txt and the log line. Cases: an access violation on the main thread; the same after
 * another filter replaced crashdump's (it must be re-installed on top within a second and chain to
 * it); a stack overflow (the report comes from the writer thread); a fault inside __try/__except
 * (the mod's GUARDED) writes nothing. The child's log is written in
 * text mode, as mp_log's is (CRLF). Files go to %TEMP%\rf4mp_crashtest.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "crashdump.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- stubs of what mp.c, hud.cpp and version.c provide ---- */
uint8_t *g_base;
static char s_logPath[MAX_PATH];
void mp_log(const char *fmt, ...)
{
    FILE *f = fopen(s_logPath, "a");
    va_list a;
    if (!f) return;
    va_start(a, fmt); vfprintf(f, fmt, a); va_end(a);
    fputc('\n', f);
    fclose(f);
}
int mp_status(char *buf, int n) { snprintf(buf, (size_t)n, "Hosting on UDP 47774 - test session"); return 0; }
int mp_world_ready(void) { return 1; }
uint32_t mp_tick(void) { return 4242; }
void hud_toast(const char *utf8) { (void)utf8; }
const char *hud_player_name(int i) { return i == 0 ? "Tester" : i == 2 ? "Third" : ""; }
const char *version_label(void) { return "test123"; }
uint64_t version_id(void) { return 0x1122334455667788ull; }
const char *version_source(void) { return "test"; }

static char s_dir[MAX_PATH];
static volatile LONG s_chained;

static LONG WINAPI prev_filter(EXCEPTION_POINTERS *ep)
{
    (void)ep;
    InterlockedIncrement(&s_chained);
    ExitProcess(0);   /* reached through crashdump's chain: the child's success */
}

static LONG WINAPI other_filter(EXCEPTION_POINTERS *ep)   /* "something replaced ours" */
{
    (void)ep;
    ExitProcess(0);
}

#pragma warning(disable: 4717)   /* recurse: the stack overflow is the point */
static int recurse(volatile char *p, int depth)
{
    volatile char pad[4096];
    pad[0] = (char)depth;
    pad[4095] = p ? p[0] : 0;
    return recurse(pad, depth + 1) + pad[1];
}

static int child(const char *mode)
{
    int i;
    FILE *f;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    g_base = (uint8_t *)calloc(1, 0xA00000);   /* a fake image for g_currentRoomId (+0x9EC578) */
    *(uint16_t *)(g_base + RVA_g_currentRoomId) = 77;
    snprintf(s_logPath, sizeof s_logPath, "%s\\rf4mp\\logs\\rf4mp_host.log", s_dir);   /* where mp_init writes it */
    f = fopen(s_logPath, "w");
    for (i = 1; i <= 300; i++) fprintf(f, "[%6d] log line %d\n", i, i);
    fclose(f);
    SetUnhandledExceptionFilter(prev_filter);
    crashdump_init(s_dir, "host");
    Sleep(300);   /* the writer thread is up (dbghelp loaded) */
    if (!strcmp(mode, "rearm")) {
        SetUnhandledExceptionFilter(other_filter);
        Sleep(1600);   /* re-installed on top within a second */
    }
    if (!strcmp(mode, "overflow")) return recurse(NULL, 0);
    if (!strcmp(mode, "guarded")) {   /* a fault the mod's own guard handles (GUARDED in mp.c): no report */
        __try { *(volatile int *)(uintptr_t)0x10 = 1; } __except (EXCEPTION_EXECUTE_HANDLER) { Sleep(1200); return 7; }
    }
    *(volatile int *)(uintptr_t)0x10 = 1;
    return 5;   /* not reached */
}

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = (char *)malloc((size_t)n + 1);
    n = (long)fread(b, 1, (size_t)n, f);
    b[n] = 0;
    fclose(f);
    return b;
}

static void clean(void)
{
    char p[MAX_PATH], q[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(p, sizeof p, "%s\\rf4mp\\crashes\\*", s_dir);
    if ((h = FindFirstFileA(p, &fd)) != INVALID_HANDLE_VALUE) {
        do { snprintf(q, sizeof q, "%s\\rf4mp\\crashes\\%s", s_dir, fd.cFileName); DeleteFileA(q); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
}

static void run_case(const char *exe, const char *mode, const char *expectCode)
{
    char cmd[MAX_PATH * 2], p[MAX_PATH], name[MAX_PATH], *txt, *unseen, *log;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 99;
    WIN32_FIND_DATAA fd;
    HANDLE h;
    clean();
    snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, mode);
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (!CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { CHECK(0, "%s: cannot start the child", mode); return; }
    if (WaitForSingleObject(pi.hProcess, 90000) != WAIT_OBJECT_0) { TerminateProcess(pi.hProcess, 98); CHECK(0, "%s: the child hung", mode); }
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    /* after a stack overflow the chained filter has no stack left to exit cleanly (the process then
     * dies of a second fault, as the game would): only the report is checked there */
    CHECK(code == 0 || !strcmp(mode, "overflow"), "%s: exit code %08lX (the chained filter was not reached)", mode, code);
    snprintf(p, sizeof p, "%s\\rf4mp\\crashes\\crash_host_*.txt", s_dir);
    h = FindFirstFileA(p, &fd);
    CHECK(h != INVALID_HANDLE_VALUE, "%s: no report", mode);
    if (h == INVALID_HANDLE_VALUE) return;
    FindClose(h);
    snprintf(name, sizeof name, "%s", fd.cFileName);
    snprintf(p, sizeof p, "%s\\rf4mp\\crashes\\%s", s_dir, name);
    txt = slurp(p);
    CHECK(txt && strstr(txt, expectCode), "%s: no '%s' in the report", mode, expectCode);
    if (txt) {
        CHECK(strstr(txt, "Mod build: test123 (id 1122334455667788, test)") != NULL, "%s: build line", mode);
        CHECK(strstr(txt, "Registers:") && strstr(txt, "  rip ") && strstr(txt, "Stack (unwound"), "%s: registers / stack", mode);
        CHECK(strstr(txt, "  #0  RF4S.exe+0x") != NULL, "%s: frame 0 in the (test) exe", mode);
        CHECK(strstr(txt, "  #1  ") != NULL, "%s: the unwind went past frame 0", mode);
        CHECK(strstr(txt, "Hosting on UDP 47774 - test session") && strstr(txt, "room 77, frame 4242") && strstr(txt, "player 3: Third"), "%s: session", mode);
        CHECK(strstr(txt, "] log line 300\r\n") && strstr(txt, "] log line 120\r\n") && !strstr(txt, "] log line 99\r\n"), "%s: the log tail (200 lines)", mode);
        if (!strcmp(mode, "av") || !strcmp(mode, "rearm")) {
            CHECK(strstr(txt, "write of address 0000000000000010") != NULL, "%s: access kind", mode);
            CHECK(strstr(txt, "(the game's main thread)") != NULL, "%s: main thread", mode);
        }
        free(txt);
    }
    snprintf(p, sizeof p, "%s\\rf4mp\\crashes\\%.*s.dmp", s_dir, (int)(strlen(name) - 4), name);
    CHECK(GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES, "%s: no minidump %s", mode, p);
    snprintf(p, sizeof p, "%s\\rf4mp\\crashes\\unseen.txt", s_dir);
    unseen = slurp(p);
    CHECK(unseen && !strncmp(unseen, name, strlen(name) - 4), "%s: unseen.txt", mode);
    free(unseen);
    log = slurp(s_logPath);
    CHECK(log && strstr(log, "CRASH: exception ") && strstr(log, "crash reports: on"), "%s: the log lines", mode);
    if (!strcmp(mode, "rearm")) CHECK(log && strstr(log, "was replaced"), "rearm: no re-install line");
    free(log);
}

int main(int argc, char **argv)
{
    char exe[MAX_PATH], p[MAX_PATH];
    const char *tmp = getenv("TEMP") ? getenv("TEMP") : ".";
    snprintf(s_dir, sizeof s_dir, "%s\\rf4mp_crashtest", tmp);
    snprintf(s_logPath, sizeof s_logPath, "%s\\rf4mp\\logs\\rf4mp_host.log", s_dir);   /* where mp_init writes it */
    if (argc > 1) return child(argv[1]);
    CreateDirectoryA(s_dir, NULL);
    snprintf(p, sizeof p, "%s\\rf4mp", s_dir); CreateDirectoryA(p, NULL);
    snprintf(p, sizeof p, "%s\\rf4mp\\logs", s_dir); CreateDirectoryA(p, NULL);
    GetModuleFileNameA(NULL, exe, sizeof exe);
    run_case(exe, "av", "Exception C0000005 (access violation) at RF4S.exe+0x");
    run_case(exe, "rearm", "Exception C0000005 (access violation) at RF4S.exe+0x");
    run_case(exe, "overflow", "Exception C00000FD (stack overflow)");
    {   /* a guarded fault: the child returns 7 normally and writes nothing */
        char cmd[MAX_PATH * 2];
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        DWORD code = 99;
        clean();
        snprintf(cmd, sizeof cmd, "\"%s\" guarded", exe);
        memset(&si, 0, sizeof si); si.cb = sizeof si;
        if (CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
            WaitForSingleObject(pi.hProcess, 30000);
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
        snprintf(p, sizeof p, "%s\\rf4mp\\crashes\\unseen.txt", s_dir);
        CHECK(code == 7 && GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES, "guarded: exit %lu, a report was written", code);
    }
    clean();
    snprintf(p, sizeof p, "%s\\rf4mp\\crashes", s_dir); RemoveDirectoryA(p);
    DeleteFileA(s_logPath);
    snprintf(p, sizeof p, "%s\\rf4mp\\logs", s_dir); RemoveDirectoryA(p);
    snprintf(p, sizeof p, "%s\\rf4mp", s_dir); RemoveDirectoryA(p);
    RemoveDirectoryA(s_dir);
    if (g_fail) { printf("crashdump_test: %d FAILED\n", g_fail); return 1; }
    printf("crashdump_test: all passed\n");
    return 0;
}
