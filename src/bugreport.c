/* bugreport.c - the one-key bug report; see bugreport.h and DESIGN.md section 16b. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "hud.h"
#include "version.h"
#include "crashdump.h"
#include "bugreport.h"
#include "zipwrite.h"
#include "report_core.h"
#include "sessrep.h"

int mp_status(char *buf, int n);          /* mp.c: the F9 panel's session line */
int mp_status_short(char *buf, int n);    /* mp.c: the HUD's status line */
int mp_player_row(int i, char *buf, int n);
int mp_world_ready(void);

#define NOTE_BYTES  1024
#define TEXT_BYTES  (24 * 1024)
#define LOG_CAP     (16u << 20)   /* the last 16 MB of a log */
#define DUMP_CAP    (64u << 20)
#define DUMPS_KEPT  3

typedef struct {
    char     text[TEXT_BYTES];   /* report.txt */
    int      textLen;
    uint8_t *bmp;                /* screenshot.bmp, or NULL */
    size_t   bmpLen;
    char     name[96];           /* bugreport_<role>_<stamp> */
    SYSTEMTIME at;
} Job;

static volatile LONG s_busy;           /* a job is being written */
static int  s_want;                    /* a request waits for the next frame */
static char s_note[NOTE_BYTES];
static char s_last[MAX_PATH + 64];     /* the panel's line */
static SRWLOCK s_lastLock = SRWLOCK_INIT;   /* s_last: written by the zip thread, read by the panel */

static void set_last(const char *fmt, ...)
{
    va_list a;
    AcquireSRWLockExclusive(&s_lastLock);
    va_start(a, fmt);
    vsnprintf(s_last, sizeof s_last, fmt, a);
    va_end(a);
    s_last[sizeof s_last - 1] = 0;
    ReleaseSRWLockExclusive(&s_lastLock);
}

int bugreport_status(char *line, int n)
{
    AcquireSRWLockShared(&s_lastLock);
    snprintf(line, (size_t)n, "%s", s_last);
    ReleaseSRWLockShared(&s_lastLock);
    return s_busy || s_want;
}

void bugreport_request(const char *note)
{
    if (s_busy || s_want) { hud_toast("A bug report is already being written"); return; }
    snprintf(s_note, sizeof s_note, "%s", note ? note : "");
    s_want = 1;
}

/* ------------------------------------------------------------------ screenshot (game thread) */

#define GL_VIEWPORT_                  0x0BA2
#define GL_READ_BUFFER_               0x0C02
#define GL_PACK_ROW_LENGTH_           0x0D02
#define GL_PACK_SKIP_ROWS_            0x0D03
#define GL_PACK_SKIP_PIXELS_          0x0D04
#define GL_PACK_ALIGNMENT_            0x0D05
#define GL_BACK_                      0x0405
#define GL_UNSIGNED_BYTE_             0x1401
#define GL_BGR_                       0x80E0
#define GL_PIXEL_PACK_BUFFER_         0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING_ 0x88ED
#define GL_READ_FRAMEBUFFER_          0x8CA8
#define GL_READ_FRAMEBUFFER_BINDING_  0x8CAA

typedef void     (WINAPI *GetIntFn)(unsigned, int *);
typedef void     (WINAPI *PixStoreFn)(unsigned, int);
typedef void     (WINAPI *ReadBufFn)(unsigned);
typedef void     (WINAPI *ReadPixFn)(int, int, int, int, unsigned, unsigned, void *);
typedef unsigned (WINAPI *GetErrFn)(void);
typedef void     (WINAPI *BindFn)(unsigned, unsigned);
typedef PROC     (WINAPI *WglProcFn)(const char *);
typedef HDC      (WINAPI *CurDcFn)(void);

/* The back buffer as the game left it (the overlay has not drawn yet), as a 24-bit BMP. Every GL
 * state touched is put back. NULL when anything is missing. */
static uint8_t *capture_bmp(size_t *len)
{
    HMODULE gl = GetModuleHandleA("opengl32.dll");   /* the game's; this DLL does not link it */
    GetIntFn   getInt  = gl ? (GetIntFn)GetProcAddress(gl, "glGetIntegerv") : NULL;
    PixStoreFn store   = gl ? (PixStoreFn)GetProcAddress(gl, "glPixelStorei") : NULL;
    ReadBufFn  readBuf = gl ? (ReadBufFn)GetProcAddress(gl, "glReadBuffer") : NULL;
    ReadPixFn  readPix = gl ? (ReadPixFn)GetProcAddress(gl, "glReadPixels") : NULL;
    GetErrFn   getErr  = gl ? (GetErrFn)GetProcAddress(gl, "glGetError") : NULL;
    WglProcFn  wglProc = gl ? (WglProcFn)GetProcAddress(gl, "wglGetProcAddress") : NULL;
    CurDcFn    curDc   = gl ? (CurDcFn)GetProcAddress(gl, "wglGetCurrentDC") : NULL;
    BindFn bindFb = wglProc ? (BindFn)wglProc("glBindFramebuffer") : NULL;
    BindFn bindBuf = wglProc ? (BindFn)wglProc("glBindBuffer") : NULL;
    HDC dc = curDc ? curDc() : NULL;
    HWND wnd = dc ? WindowFromDC(dc) : NULL;
    RECT rc;
    int w, h, row, i, oldFb = 0, oldPack = 0, oldAlign = 4, oldRow = 0, oldSkipR = 0, oldSkipP = 0, oldRead = GL_BACK_;
    uint8_t *bmp;
    if (!getInt || !store || !readBuf || !readPix || !getErr || !wnd || !GetClientRect(wnd, &rc)) return NULL;
    w = rc.right - rc.left; h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return NULL;
    row = (w * 3 + 3) & ~3;
    if (!(bmp = (uint8_t *)malloc(54 + (size_t)row * (size_t)h))) return NULL;
    rc_bmp_header(bmp, w, h);
    for (i = 0; i < 16 && getErr(); i++) {}
    if (bindFb) getInt(GL_READ_FRAMEBUFFER_BINDING_, &oldFb);
    if (bindBuf) getInt(GL_PIXEL_PACK_BUFFER_BINDING_, &oldPack);
    getInt(GL_PACK_ALIGNMENT_, &oldAlign);
    getInt(GL_PACK_ROW_LENGTH_, &oldRow);
    getInt(GL_PACK_SKIP_ROWS_, &oldSkipR);
    getInt(GL_PACK_SKIP_PIXELS_, &oldSkipP);
    if (bindFb && oldFb) bindFb(GL_READ_FRAMEBUFFER_, 0);
    getInt(GL_READ_BUFFER_, &oldRead);
    if (bindBuf && oldPack) bindBuf(GL_PIXEL_PACK_BUFFER_, 0);
    store(GL_PACK_ALIGNMENT_, 4);   /* rows padded to 4 bytes, as in a BMP */
    store(GL_PACK_ROW_LENGTH_, 0);
    store(GL_PACK_SKIP_ROWS_, 0);
    store(GL_PACK_SKIP_PIXELS_, 0);
    readBuf(GL_BACK_);
    readPix(0, 0, w, h, GL_BGR_, GL_UNSIGNED_BYTE_, bmp + 54);   /* bottom-up rows, like the BMP */
    i = (int)getErr();
    readBuf((unsigned)oldRead);
    store(GL_PACK_ALIGNMENT_, oldAlign);
    store(GL_PACK_ROW_LENGTH_, oldRow);
    store(GL_PACK_SKIP_ROWS_, oldSkipR);
    store(GL_PACK_SKIP_PIXELS_, oldSkipP);
    if (bindBuf && oldPack) bindBuf(GL_PIXEL_PACK_BUFFER_, (unsigned)oldPack);
    if (bindFb && oldFb) bindFb(GL_READ_FRAMEBUFFER_, (unsigned)oldFb);
    if (i) { mp_log("bug report: no screenshot (GL error %X)", i); free(bmp); return NULL; }
    *len = 54 + (size_t)row * (size_t)h;
    return bmp;
}

/* ------------------------------------------------------------------ report.txt (game thread) */

static void tx(Job *j, const char *fmt, ...)
{
    va_list a;
    int n;
    if (j->textLen >= TEXT_BYTES - 1) return;
    va_start(a, fmt);
    n = vsnprintf(j->text + j->textLen, (size_t)(TEXT_BYTES - 1 - j->textLen), fmt, a);
    va_end(a);
    j->textLen = n < 0 || j->textLen + n > TEXT_BYTES - 1 ? TEXT_BYTES - 1 : j->textLen + n;
    j->text[j->textLen] = 0;
}

static void describe(Job *j)
{
    char line[512];
    const char *role = crashdump_role();
    int i;
    SYSTEMTIME *t = &j->at;
    tx(j, "RF4S multiplayer bug report\r\n===========================\r\n");
    tx(j, "Time: %04d-%02d-%02d %02d:%02d:%02d (this PC's clock)\r\n", t->wYear, t->wMonth, t->wDay, t->wHour, t->wMinute, t->wSecond);
    tx(j, "Mod build: %s (id %016llX, %s)\r\n", version_label(), (unsigned long long)version_id(), version_source());
    tx(j, "Mode/log: %s (rf4mp_%s.log)\r\n", role, role);
    tx(j, "System: %s\r\n", crashdump_system());
    tx(j, "Player name: %s\r\n", hud_local_name());
    tx(j, "\r\nNote:\r\n%s\r\n", s_note[0] ? s_note : "(none)");
    tx(j, "\r\nSession:\r\n");
    if (strcmp(role, "solo")) {
        if (mp_status(line, sizeof line) >= 0) tx(j, "  %s\r\n", line);
        if (mp_status_short(line, sizeof line)) tx(j, "  %s\r\n", line);
        for (i = 0; i < 4; i++) {
            const char *nm = hud_player_name(i);
            if (mp_player_row(i, line, sizeof line)) tx(j, "  %s%s%s\r\n", line, nm[0] ? " - " : "", nm);
            else if (nm[0]) tx(j, "  Player %d: %s\r\n", i + 1, nm);
        }
    } else tx(j, "  mode=off (multiplayer off)\r\n");
    tx(j, "  world loaded: %s, room %u, frame %u\r\n", mp_world_ready() ? "yes" : "no",
       (unsigned)RF4V(uint16_t, RVA_g_currentRoomId), (unsigned)mp_tick());
}

/* ------------------------------------------------------------------ the zip (its own thread) */

/* Reads a file that the game may still be writing (the open log). cap: keep only its last cap bytes. */
static uint8_t *read_file(const char *path, size_t cap, size_t *len, FILETIME *mt, int *cut)
{
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER size, at;
    uint8_t *buf;
    DWORD got = 0;
    size_t n;
    *cut = 0;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0) { CloseHandle(h); return NULL; }
    GetFileTime(h, NULL, NULL, mt);
    n = (size_t)size.QuadPart;
    if (n > cap) { at.QuadPart = (LONGLONG)(n - cap); SetFilePointerEx(h, at, NULL, FILE_BEGIN); n = cap; *cut = 1; }
    if (!(buf = (uint8_t *)malloc(n ? n : 1))) { CloseHandle(h); return NULL; }
    if (n && (!ReadFile(h, buf, (DWORD)n, &got, NULL))) got = 0;
    CloseHandle(h);
    *len = got;
    return buf;
}

static void dos_of(const FILETIME *ft, uint16_t *t, uint16_t *d)
{
    FILETIME lt;
    SYSTEMTIME s;
    if (!FileTimeToLocalFileTime(ft, &lt) || !FileTimeToSystemTime(&lt, &s)) { GetLocalTime(&s); }
    zip_dos_time(s.wYear, s.wMonth, s.wDay, s.wHour, s.wMinute, s.wSecond, t, d);
}

typedef struct { ZipWriter z; char list[8192]; int listLen, files; } Zip;

static void listed(Zip *z, const char *name, size_t len, int cut)
{
    int n = snprintf(z->list + z->listLen, sizeof z->list - (size_t)z->listLen, "  %s (%llu bytes%s)\r\n", name,
                     (unsigned long long)len, cut ? ", only its end" : "");
    if (n > 0 && z->listLen + n < (int)sizeof z->list) z->listLen += n;
    z->files++;
}

static void add_file(Zip *z, const char *path, const char *zname, size_t cap)
{
    FILETIME mt;
    uint16_t t, d;
    size_t len = 0;
    int cut;
    uint8_t *buf = read_file(path, cap, &len, &mt, &cut);
    if (!buf) return;
    dos_of(&mt, &t, &d);
    if (zip_add(&z->z, zname, buf, len, 1, t, d)) listed(z, zname, len, cut);
    free(buf);
}

/* Every file matching dir\pattern into zdir/ (newest first when keep > 0: only the newest keep). */
static void add_matching(Zip *z, const char *dir, const char *pattern, const char *zdir, size_t cap, int keep)
{
    WIN32_FIND_DATAA fd;
    char path[MAX_PATH], zname[96];
    HANDLE f;
    struct { char name[MAX_PATH]; FILETIME t; } found[64];
    int n = 0, i, k;
    snprintf(path, sizeof path, "%s\\%s", dir, pattern);
    if ((f = FindFirstFileA(path, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (n < 64) { snprintf(found[n].name, MAX_PATH, "%s", fd.cFileName); found[n].t = fd.ftLastWriteTime; n++; }
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    for (i = 1; i < n; i++)   /* newest first */
        for (k = i; k > 0 && CompareFileTime(&found[k].t, &found[k - 1].t) > 0; k--) {
            char tmp[MAX_PATH]; FILETIME tt = found[k].t;
            memcpy(tmp, found[k].name, MAX_PATH); memcpy(found[k].name, found[k - 1].name, MAX_PATH); memcpy(found[k - 1].name, tmp, MAX_PATH);
            found[k].t = found[k - 1].t; found[k - 1].t = tt;
        }
    for (i = 0; i < n && (keep <= 0 || i < keep); i++) {
        if (!_stricmp(found[i].name, "unseen.txt")) continue;
        snprintf(path, sizeof path, "%s\\%s", dir, found[i].name);
        snprintf(zname, sizeof zname, "%s/%.80s", zdir, found[i].name);
        add_file(z, path, zname, cap);
    }
}

static DWORD WINAPI write_job(LPVOID p)
{
    Job *j = (Job *)p;
    static Zip z;   /* one job at a time (s_busy) */
    const char *dir = crashdump_game_dir();
    char path[MAX_PATH], part[MAX_PATH], sub[MAX_PATH], rel[160];
    uint16_t t, d;
    int ok;
    memset(&z, 0, sizeof z);
    snprintf(sub, sizeof sub, "%s\\rf4mp", dir);  CreateDirectoryA(sub, NULL);
    snprintf(sub, sizeof sub, "%s\\rf4mp\\reports", dir);  CreateDirectoryA(sub, NULL);
    snprintf(path, sizeof path, "%s\\%s.zip", sub, j->name);
    snprintf(part, sizeof part, "%s.part", path);
    snprintf(rel, sizeof rel, "rf4mp\\reports\\%s.zip", j->name);
    zip_dos_time(j->at.wYear, j->at.wMonth, j->at.wDay, j->at.wHour, j->at.wMinute, j->at.wSecond, &t, &d);
    if (!zip_open(&z.z, part)) {
        mp_log("bug report: could not create %s", part);
        hud_toast("Could not write the bug report (rf4mp\\reports)");
        set_last("Could not write the bug report");
        goto done;
    }
    if (j->bmp && zip_add(&z.z, "screenshot.bmp", j->bmp, j->bmpLen, 1, t, d)) listed(&z, "screenshot.bmp", j->bmpLen, 0);
    snprintf(sub, sizeof sub, "%s\\rf4mp\\logs", dir);   /* every role's current log and the kept ones */
    add_matching(&z, sub, "*.log", "logs", LOG_CAP, 0);
    add_matching(&z, sub, "session_*.txt", "logs", LOG_CAP, 0);   /* the session summaries (sessrep.c) */
    snprintf(sub, sizeof sub, "%s\\rf4mp\\crashes", dir);
    add_matching(&z, sub, "*.txt", "crashes", LOG_CAP, 0);
    add_matching(&z, sub, "*.dmp", "crashes", DUMP_CAP, DUMPS_KEPT);
    {   /* rf4mp.ini, secret-looking values removed */
        FILETIME mt;
        size_t len = 0;
        int cut;
        uint8_t *ini;
        snprintf(sub, sizeof sub, "%s\\rf4mp.ini", dir);
        if ((ini = read_file(sub, 1u << 20, &len, &mt, &cut))) {
            char *clean = (char *)malloc(len + 1);
            uint16_t it, id;
            dos_of(&mt, &it, &id);
            if (clean) {
                int n = rc_ini_sanitize((const char *)ini, (int)len, clean, (int)len + 1);
                if (zip_add(&z.z, "rf4mp.ini", clean, (size_t)n, 1, it, id)) listed(&z, "rf4mp.ini", (size_t)n, 0);
                free(clean);
            }
            free(ini);
        }
    }
    tx(j, "\r\nFiles in this zip:\r\n%s  report.txt\r\n", z.list);
    zip_add(&z.z, "report.txt", j->text, (size_t)j->textLen, 1, t, d);
    ok = zip_close(&z.z);
    if (ok) {
        DeleteFileA(path);
        ok = MoveFileA(part, path);
    }
    if (!ok) {
        DeleteFileA(part);
        mp_log("bug report: writing %s failed", path);
        hud_toast("Could not write the bug report (disk full?)");
        set_last("Could not write the bug report");
    } else {
        mp_log("bug report: %s (%d files)", path, z.files + 1);
        hud_toastf("Bug report saved: %s (in the game folder)", rel);
        set_last("Saved: %s (in the game folder)", rel);
    }
done:
    free(j->bmp);
    free(j);
    InterlockedExchange(&s_busy, 0);
    return 0;
}

/* ------------------------------------------------------------------ per frame */

static int ctrl_f12(void)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_F12) & 0x8000);
}

void bugreport_frame(void)
{
    static int wasDown;
    int down = ctrl_f12();
    Job *j;
    HANDLE th;
    char stamp[32];
    crashdump_frame();
    if (down && !wasDown) bugreport_request(NULL);   /* the key: no note */
    wasDown = down;
    if (!s_want) return;
    s_want = 0;
    if (InterlockedCompareExchange(&s_busy, 1, 0) != 0) return;
    if (!(j = (Job *)calloc(1, sizeof *j))) { InterlockedExchange(&s_busy, 0); return; }
    GetLocalTime(&j->at);
    rc_stamp(stamp, sizeof stamp, j->at.wYear, j->at.wMonth, j->at.wDay, j->at.wHour, j->at.wMinute, j->at.wSecond);
    snprintf(j->name, sizeof j->name, "bugreport_%s_%s", crashdump_role(), stamp);
    j->bmp = capture_bmp(&j->bmpLen);
    sessrep_write_now();   /* the running session's summary, fresh, before the thread zips rf4mp\logs */
    describe(j);
    mp_log("bug report requested%s%s", s_note[0] ? ": " : "", s_note);
    set_last("Writing the bug report ...");
    hud_toast("Making a bug report ...");
    if (!(th = CreateThread(NULL, 0, write_job, j, 0, NULL))) {
        free(j->bmp); free(j);
        InterlockedExchange(&s_busy, 0);
        hud_toast("Could not start the bug report");
        return;
    }
    CloseHandle(th);
}
