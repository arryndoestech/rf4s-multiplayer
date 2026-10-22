/* sessrep.c - the session summary; see sessrep.h and DESIGN.md section 16b ("Session summary").
 * The book and the text are sessrep_logic.h (offline-tested); this file is the glue: the clock, the
 * per-frame poll of the players, the log-line tap, the file and its retention. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "sessrep.h"
#include "sessrep_logic.h"
#include "hud.h"
#include "net.h"
#include "version.h"
#include "apsession.h"
#include "fault.h"
#include "desync.h"
#include "stats.h"

void mp_log(const char *fmt, ...);
int  mp_player_row(int i, char *buf, int n);
int  mp_player_index(void);
int  mp_is_host(void);

#define WRITE_EVERY_MS (10u * 60u * 1000u)
#define POLL_FRAMES    30

static CRITICAL_SECTION s_cs;      /* the book: the tap runs on every thread that logs */
static CRITICAL_SECTION s_wcs;     /* one write at a time (game thread; the unload's thread) */
static int       s_ready, s_off;
static char      s_dir[MAX_PATH], s_role[16];
static SrSession s_s;
static DWORD     s_t0, s_lastWrite;
static int       s_hadNet, s_wasNet, s_wantWrite, s_written;
static char      s_path[MAX_PATH];

/* ------------------------------------------------------------------ clock */

static void stamps(char *full, int nf, char *hms, int nh, char *stamp, int ns)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    if (full) snprintf(full, nf, "%04u-%02u-%02u %02u:%02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    if (hms) snprintf(hms, nh, "%02u:%02u:%02u", t.wHour, t.wMinute, t.wSecond);
    if (stamp) snprintf(stamp, ns, "%04u%02u%02u_%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
}

void sessrep_clock(char *buf, int n)
{
    SYSTEMTIME lt, ut;
    FILETIME lf, uf;
    long long d;
    int mins, a;
    char off[16];
    GetSystemTime(&ut);
    GetLocalTime(&lt);
    SystemTimeToFileTime(&lt, &lf);
    SystemTimeToFileTime(&ut, &uf);
    d = (long long)(((ULONGLONG)lf.dwHighDateTime << 32 | lf.dwLowDateTime) - ((ULONGLONG)uf.dwHighDateTime << 32 | uf.dwLowDateTime));
    mins = (int)((d >= 0 ? d + 300000000LL : d - 300000000LL) / 600000000LL);   /* 100 ns units, to the minute */
    a = mins < 0 ? -mins : mins;
    if (a % 60) snprintf(off, sizeof off, "utc%c%d:%02d", mins < 0 ? '-' : '+', a / 60, a % 60);
    else snprintf(off, sizeof off, "utc%c%d", mins < 0 ? '-' : '+', a / 60);
    snprintf(buf, n, "clock: %04u-%02u-%02u %02u:%02u:%02u.%03u local, %s", lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute,
             lt.wSecond, lt.wMilliseconds, off);
}

/* ------------------------------------------------------------------ the file */

static void retire_old(void)
{
    WIN32_FIND_DATAA fd;
    HANDLE f;
    char pat[MAX_PATH], path[MAX_PATH];
    static char names[64][MAX_PATH];
    const char *list[64];
    uint8_t del[64];
    int n = 0, i;
    snprintf(pat, sizeof pat, "%s\\rf4mp\\logs\\session_*.txt", s_dir);
    if ((f = FindFirstFileA(pat, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (n < 64) { snprintf(names[n], MAX_PATH, "%s", fd.cFileName); list[n] = names[n]; n++; }
    } while (FindNextFileA(f, &fd));
    FindClose(f);
    if (sr_retire(list, n, SR_KEEP, del) <= 0) return;
    for (i = 0; i < n; i++)
        if (del[i]) { snprintf(path, sizeof path, "%s\\rf4mp\\logs\\%s", s_dir, names[i]); DeleteFileA(path); }
}

/* the facts read at write time (outside s_cs: mp_fault_line takes the fault lock, which is held while
 * fault_frame_end logs) */
static void gather(SrFacts *f)
{
    ds_stats st;
    int i, n;
    memset(f, 0, sizeof *f);
    stamps(f->written, sizeof f->written, NULL, 0, NULL, 0);
    f->length_s = (GetTickCount() - s_t0) / 1000;
    if (desync_stats_copy(&st)) {
        f->have_desync = 1;
        f->ds_reports = st.reports; f->ds_results = st.results; f->ds_compared = st.compared; f->ds_skipped = st.skipped;
        f->ds_mismatches = st.mismatches; f->ds_repairs = st.repairs; f->ds_resyncs = st.resyncs; f->ds_limited = st.limited;
        f->ds_busy = st.busy; f->ds_extra = st.extra_mismatches;
    }
    if (!apsession_status(f->archipelago, sizeof f->archipelago)) f->archipelago[0] = 0;
    stats_format_lines(f->stats, sizeof f->stats, s_t0);   /* this record's session stats (stats.c) */
    n = mp_fault_count();
    for (i = 0; i < n; i++) {
        char line[SR_LINE];
        int r = mp_fault_line(i, line, sizeof line);
        if (!r) continue;
        if (r == 2) f->book_off++;
        if (!strncmp(line, "since the start", 15)) f->book_startup++;
        if (f->nbook < 16) {
            snprintf(f->book[f->nbook], SR_LINE, "%s%s", r == 2 ? "[off] " : "", line);
            f->nbook++;
        }
    }
}

static void write_now(void)
{
    static SrSession copy;
    static SrFacts facts;
    static char text[48 * 1024];
    char path[MAX_PATH];
    HANDLE h;
    DWORD wr;
    int len, first;
    EnterCriticalSection(&s_wcs);
    gather(&facts);
    EnterCriticalSection(&s_cs);
    if (!s_s.open) { LeaveCriticalSection(&s_cs); LeaveCriticalSection(&s_wcs); return; }
    copy = s_s;
    s_wantWrite = 0;
    LeaveCriticalSection(&s_cs);
    if (!copy.self_name[0]) sr_copy(copy.self_name, sizeof copy.self_name, hud_local_name());
    len = sr_format(&copy, &facts, text, sizeof text);
    first = !s_written;
    if (first) {   /* the name: session_<role>_<stamp>.txt, _2.. when that one exists */
        int k;
        char dir[MAX_PATH];
        snprintf(dir, sizeof dir, "%s\\rf4mp", s_dir);  CreateDirectoryA(dir, NULL);
        snprintf(dir, sizeof dir, "%s\\rf4mp\\logs", s_dir);  CreateDirectoryA(dir, NULL);
        snprintf(s_path, sizeof s_path, "%s\\session_%s_%s.txt", dir, copy.role, copy.stamp);
        for (k = 2; k < 10 && GetFileAttributesA(s_path) != INVALID_FILE_ATTRIBUTES; k++)
            snprintf(s_path, sizeof s_path, "%s\\session_%s_%s_%d.txt", dir, copy.role, copy.stamp, k);
    }
    snprintf(path, sizeof path, "%s", s_path);
    h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        WriteFile(h, text, (DWORD)len, &wr, NULL);
        CloseHandle(h);
        s_written = 1;
    }
    s_lastWrite = GetTickCount();
    LeaveCriticalSection(&s_wcs);
    if (first) {
        retire_old();
        if (h != INVALID_HANDLE_VALUE) mp_log("session summary: %s", path);
        else mp_log("session summary: could not write %s", path);
    }
}

/* ------------------------------------------------------------------ the book */

static void open_record(void)   /* under s_cs */
{
    char full[24], stamp[20], build[80];
    stamps(full, sizeof full, NULL, 0, stamp, sizeof stamp);
    snprintf(build, sizeof build, "%s (id %016llX, %s)", version_label(), (unsigned long long)version_id(), version_source());
    sr_open(&s_s, s_role, build, full, stamp);
    s_t0 = GetTickCount();
    s_hadNet = 0;
    s_written = 0;
    s_wantWrite = 1;
}

void sessrep_init(const char *gameDir, const char *role)
{
    if (s_ready) return;
    InitializeCriticalSection(&s_cs);
    InitializeCriticalSection(&s_wcs);
    snprintf(s_dir, sizeof s_dir, "%s", gameDir ? gameDir : ".");
    snprintf(s_role, sizeof s_role, "%s", role && role[0] ? role : "solo");
    s_ready = 1;
}

void sessrep_line(const char *line)
{
    char hms[12];
    int k;
    if (!s_ready || !line) return;
    k = sr_classify(line);
    if (k < 0) return;
    stamps(NULL, 0, hms, sizeof hms, NULL, 0);
    EnterCriticalSection(&s_cs);
    if (k == SRC_JOIN_FAIL && (!s_s.open || s_s.ended)) open_record();   /* a join that failed is a record too */
    if (s_s.open && !s_s.ended) {
        sr_on_line(&s_s, line, hms);
        if (k == SRC_JOIN_FAIL || k == SRC_FAULT) s_wantWrite = 1;
    }
    LeaveCriticalSection(&s_cs);
}

static void frame_body(int netUp)
{
    static uint32_t frame;
    int end = 0, want, i;
    frame++;
    EnterCriticalSection(&s_cs);
    if (netUp && (!s_s.open || s_s.ended)) open_record();
    if (s_s.open && !s_s.ended) {
        if (netUp) s_hadNet = 1;
        if (s_hadNet && !netUp && s_wasNet) {   /* the network went down: Shift+F10, the host left, a timeout */
            char full[24];
            stamps(full, sizeof full, NULL, 0, NULL, 0);
            sr_end(&s_s, full, NULL);
            end = 1;
        }
    }
    LeaveCriticalSection(&s_cs);
    s_wasNet = netUp;
    if (s_s.open && !s_s.ended && (frame % POLL_FRAMES == 0 || s_wantWrite)) {
        char hms[12], row[160];
        int me = mp_player_index(), host = mp_is_host();
        const char *self = hud_local_name();
        stamps(NULL, 0, hms, sizeof hms, NULL, 0);
        for (i = 0; i < SR_PLAYERS; i++) {
            int present = i != me && netUp && mp_player_row(i, row, sizeof row);
            int q = present && netUp && (host ? i > 0 : i == 0) ? net_quiet_ms(i) : -1;
            EnterCriticalSection(&s_cs);
            if (i == me) { s_s.self_index = me; if (self && self[0]) sr_copy(s_s.self_name, sizeof s_s.self_name, self); }
            else sr_player(&s_s, i, present, hud_player_name(i), hms);
            if (q > 0) sr_quiet(&s_s, i, q);
            LeaveCriticalSection(&s_cs);
        }
    }
    want = s_wantWrite || end || (s_s.open && !s_s.ended && GetTickCount() - s_lastWrite >= WRITE_EVERY_MS);
    if (want && s_s.open) write_now();
}

void sessrep_frame(int netUp)
{
    if (!s_ready || s_off) return;
    __try { frame_body(netUp); }
    __except (mp_fault_filter(GetExceptionInformation(), "sessrep", "the session summary", "no more summaries this run")) { s_off = 1; }
}

void sessrep_end(const char *why)
{
    char full[24];
    int was;
    if (!s_ready || s_off) return;
    EnterCriticalSection(&s_cs);
    was = s_s.open && !s_s.ended;
    if (was) { stamps(full, sizeof full, NULL, 0, NULL, 0); sr_end(&s_s, full, why); }
    LeaveCriticalSection(&s_cs);
    if (was) write_now();
}

void sessrep_write_now(void)
{
    if (!s_ready || s_off) return;
    if (s_s.open && !s_s.ended) write_now();
}
