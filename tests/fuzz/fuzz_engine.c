/* fuzz_engine.c - a small self-contained mutation fuzzer for the offline harnesses (fuzz.h; DESIGN.md
 * section 17 "Fuzz harnesses"; build and run: tests\build_fuzz.bat). Compiled WITHOUT coverage
 * instrumentation, so only the harness and the code it includes count as coverage.
 *
 *   fz_x.exe [-t seconds] [-n iterations] [-s seed] [-o crashdir] [-hang ms] [-q]
 *   fz_x.exe file...          run each file once (a reproducer); exit 0 = no crash
 *   fz_x.exe -min file        shrink a crashing input (each candidate runs in a child process),
 *                             written to file.min
 *
 * Deterministic: the same seed (-s, default 1) and harness give the same inputs. Crashes (ASan reports
 * through __asan_set_death_callback, SEH exceptions, abort, /RTC failures in builds without ASan, a
 * fuzz_fail invariant, an input running longer than -hang ms) save the input as
 * <crashdir>\<name>-<kind>-<fnv32>.bin and end the process with a non-zero code. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include "fuzz.h"
#ifdef __SANITIZE_ADDRESS__
#include <sanitizer/asan_interface.h>
#else
#include <rtcapi.h>
#endif

/* ------------------------------------------------------------------ coverage (the harness's TU) */
#ifdef FUZZ_COVERAGE
/* MSVC /fsanitize-coverage=inline-8bit-counters puts one counter per edge into .sancov$E between the
 * markers it emits in .sancov$D / .sancov$F of each instrumented object; _Sancov8bitUsed is what a
 * coverage runtime (libFuzzer) would define. */
char _Sancov8bitUsed = 1;
extern uint8_t __sancov$8bitCountersStart, __sancov$8bitCountersEnd;
#endif

/* ------------------------------------------------------------------ state */
typedef struct { uint8_t *d; size_t n; } Blob;

static Blob   *s_corpus;
static int     s_ncorpus, s_capcorpus;
static size_t  s_corpusBytes;
static Blob    s_tok[256];
static int     s_ntok;
static size_t  s_max = 4096;
static void  (*s_fixup)(uint8_t *, size_t *, size_t);
static uint64_t s_rng = 1;
static char    s_crashDir[MAX_PATH] = "fuzz_crashes";
static char    s_work[MAX_PATH];
static int     s_quiet;
static volatile const uint8_t *s_cur;   /* the input running now (saved on a crash) */
static volatile size_t s_curN;
static volatile LONG s_saved;
static volatile ULONGLONG s_iterStart;  /* GetTickCount64 at the start of the running input, 0 = none */
static DWORD   s_hangMs = 3000;
static uint8_t *s_virgin;               /* per counter: bucket bits seen so far */
static size_t  s_ncounters;

/* ------------------------------------------------------------------ helpers */
static uint32_t rnd(void)
{
    uint64_t x = s_rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    s_rng = x;
    return (uint32_t)((x * 0x2545F4914F6CDD1Dull) >> 32);
}
static uint32_t below(uint32_t n) { return n ? rnd() % n : 0; }

static uint32_t fnv32(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    while (n--) h = (h ^ *p++) * 16777619u;
    return h;
}

static void save_input(const char *kind)
{
    char path[MAX_PATH];
    const uint8_t *p = (const uint8_t *)s_cur;
    size_t n = s_curN;
    FILE *f;
    if (InterlockedExchange(&s_saved, 1)) return;
    if (!p) { fprintf(stderr, "fuzz %s: %s outside an input (setup)\n", fuzz_name(), kind); return; }
    CreateDirectoryA(s_crashDir, NULL);
    snprintf(path, sizeof path, "%s\\%s-%s-%08x.bin", s_crashDir, fuzz_name(), kind, fnv32(p, n));
    if ((f = fopen(path, "wb")) != NULL) { fwrite(p, 1, n, f); fclose(f); }
    fprintf(stderr, "fuzz %s: %s, input (%u bytes) saved to %s\n", fuzz_name(), kind, (unsigned)n, path);
    fflush(stderr);
}

void fuzz_fail(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "fuzz %s: invariant failed: ", fuzz_name());
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
    save_input("invariant");
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 3);
}

void fuzz_seed(const void *p, size_t n)
{
    Blob b;
    if (s_ncorpus == s_capcorpus) {
        int cap = s_capcorpus ? s_capcorpus * 2 : 256;
        Blob *nb = (Blob *)realloc(s_corpus, (size_t)cap * sizeof *nb);
        if (!nb) return;
        s_corpus = nb; s_capcorpus = cap;
    }
    b.n = n;
    b.d = (uint8_t *)malloc(n ? n : 1);
    if (!b.d) return;
    if (n) memcpy(b.d, p, n);
    s_corpus[s_ncorpus++] = b;
    s_corpusBytes += n;
}

void fuzz_token(const void *p, size_t n)
{
    if (s_ntok >= (int)(sizeof s_tok / sizeof *s_tok) || !n || n > 64) return;
    s_tok[s_ntok].d = (uint8_t *)malloc(n);
    if (!s_tok[s_ntok].d) return;
    memcpy(s_tok[s_ntok].d, p, n);
    s_tok[s_ntok++].n = n;
}

void fuzz_set_max(size_t n) { if (n >= 16) s_max = n; }
void fuzz_set_fixup(void (*fn)(uint8_t *d, size_t *n, size_t cap)) { s_fixup = fn; }

const char *fuzz_workdir(void)
{
    if (!s_work[0]) {
        char exe[MAX_PATH], *sl;
        GetModuleFileNameA(NULL, exe, sizeof exe);
        if ((sl = strrchr(exe, '\\')) != NULL) *sl = 0;
        snprintf(s_work, sizeof s_work, "%s\\work", exe);
        CreateDirectoryA(s_work, NULL);
        snprintf(s_work, sizeof s_work, "%s\\work\\%s", exe, fuzz_name());
        CreateDirectoryA(s_work, NULL);
    }
    return s_work;
}

/* ------------------------------------------------------------------ crash hooks */
#ifdef __SANITIZE_ADDRESS__
static void on_asan_death(void) { save_input("asan"); }
#else
static int __cdecl on_rtc(int type, const wchar_t *file, int line, const wchar_t *mod, const wchar_t *fmt, ...)
{
    (void)mod; (void)fmt;
    fprintf(stderr, "fuzz %s: /RTC check %d failed at %ls:%d\n", fuzz_name(), type, file ? file : L"?", line);
    save_input("rtc");
    TerminateProcess(GetCurrentProcess(), 2);
    return 0;
}
#endif

static void on_abort(int sig) { (void)sig; save_input("abort"); TerminateProcess(GetCurrentProcess(), 2); }

static LONG WINAPI on_unhandled(EXCEPTION_POINTERS *e)
{
    char kind[48];
    snprintf(kind, sizeof kind, "seh%08lx", (unsigned long)e->ExceptionRecord->ExceptionCode);
    fprintf(stderr, "fuzz %s: exception %08lX at %p\n", fuzz_name(), (unsigned long)e->ExceptionRecord->ExceptionCode, e->ExceptionRecord->ExceptionAddress);
    save_input(kind);
    TerminateProcess(GetCurrentProcess(), 2);
    return EXCEPTION_EXECUTE_HANDLER;
}

static DWORD WINAPI watchdog(LPVOID arg)
{
    (void)arg;
    for (;;) {
        ULONGLONG t = s_iterStart;
        Sleep(100);
        if (t && t == s_iterStart && GetTickCount64() - t > s_hangMs) {
            fprintf(stderr, "fuzz %s: an input ran longer than %lu ms\n", fuzz_name(), (unsigned long)s_hangMs);
            save_input("hang");
            TerminateProcess(GetCurrentProcess(), 4);
        }
    }
}

/* ------------------------------------------------------------------ running one input */
#ifndef __SANITIZE_ADDRESS__
/* without ASan: the input ends right at a PAGE_NOACCESS page, so an over-read of it faults */
static uint8_t *s_gbuf;
static size_t   s_gsize;
static uint8_t *guarded(const uint8_t *d, size_t n)
{
    size_t need = ((n + 4095) & ~(size_t)4095) + 4096;
    DWORD old;
    if (need > s_gsize) {
        if (s_gbuf) VirtualFree(s_gbuf, 0, MEM_RELEASE);
        s_gbuf = (uint8_t *)VirtualAlloc(NULL, need, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!s_gbuf) { fprintf(stderr, "out of memory\n"); exit(1); }
        s_gsize = need;
        VirtualProtect(s_gbuf + need - 4096, 4096, PAGE_NOACCESS, &old);
    }
    memcpy(s_gbuf + s_gsize - 4096 - n, d, n);
    return s_gbuf + s_gsize - 4096 - n;
}
#endif

/* runs d[0..n); returns 1 when it reached new coverage */
static int run_input(const uint8_t *d, size_t n)
{
    uint8_t *buf;
    int fresh = 0;
#ifdef __SANITIZE_ADDRESS__
    buf = (uint8_t *)malloc(n ? n : 1);   /* exactly n bytes: ASan sees a read one past the end */
    if (!buf) return 0;
    if (n) memcpy(buf, d, n);
#else
    buf = guarded(d, n);
#endif
    s_cur = buf; s_curN = n;
    s_iterStart = GetTickCount64();
    fuzz_one(buf, n);
    s_iterStart = 0;
    s_cur = NULL; s_curN = 0;
#ifdef __SANITIZE_ADDRESS__
    free(buf);
#endif
#ifdef FUZZ_COVERAGE
    {
        uint8_t *c = &__sancov$8bitCountersStart;
        size_t i;
        for (i = 0; i < s_ncounters; i++) {
            uint8_t v = c[i], b;
            if (!v) continue;
            c[i] = 0;
            b = v == 1 ? 1 : v == 2 ? 2 : v == 3 ? 4 : v < 8 ? 8 : v < 16 ? 16 : v < 32 ? 32 : v < 128 ? 64 : 128;
            if (!(s_virgin[i] & b)) { s_virgin[i] |= b; fresh = 1; }
        }
    }
#endif
    return fresh;
}

/* ------------------------------------------------------------------ mutation */
static const int64_t k_interesting[] = {
    0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 100, 127, 128, 255, 256, 511, 512, 1000, 1023, 1024, 4095, 4096,
    32767, 32768, 65535, 65536, 0x7FFFFFFF, 0x80000000ll, 0xFFFFFFFFll, 0x100000000ll, 0x7FFFFFFFFFFFFFFFll,
    -1, -2, -128, -129, -32768, -32769, 0x1000000, 0x4000000, 0xFFFFFF
};
#define NINT ((int)(sizeof k_interesting / sizeof *k_interesting))

static void put_le(uint8_t *p, int w, uint64_t v) { int i; for (i = 0; i < w; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put_be(uint8_t *p, int w, uint64_t v) { int i; for (i = 0; i < w; i++) p[w - 1 - i] = (uint8_t)(v >> (8 * i)); }
static uint64_t get_le(const uint8_t *p, int w) { uint64_t v = 0; int i; for (i = w - 1; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint64_t get_be(const uint8_t *p, int w) { uint64_t v = 0; int i; for (i = 0; i < w; i++) v = v << 8 | p[i]; return v; }

static int insert_bytes(uint8_t *d, size_t *n, size_t cap, size_t at, const uint8_t *src, size_t k)
{
    if (*n + k > cap) k = cap - *n;
    if (!k) return 0;
    memmove(d + at + k, d + at, *n - at);
    if (src) memcpy(d + at, src, k);
    *n += k;
    return (int)k;
}

static void mutate_once(uint8_t *d, size_t *n, size_t cap)
{
    size_t at, k;
    int w;
    uint64_t v;
    switch (below(15)) {
    case 0:   /* flip a bit */
        if (*n) d[below((uint32_t)*n)] ^= (uint8_t)(1u << below(8));
        break;
    case 1:   /* a random byte */
        if (*n) d[below((uint32_t)*n)] = (uint8_t)rnd();
        break;
    case 2:   /* an interesting byte */
        if (*n) { static const uint8_t ib[] = { 0, 1, 0x7F, 0x80, 0xFF, 0x20, '"', '\\', '{', '[', ':', ',', '-', '0', 0x0A, 0x10, 0x40 }; d[below((uint32_t)*n)] = ib[below(sizeof ib)]; }
        break;
    case 3: case 4:   /* an interesting 2/4/8-byte value, either byte order */
        w = 2 << below(3);
        if (*n < (size_t)w) break;
        at = below((uint32_t)(*n - w + 1));
        v = (uint64_t)k_interesting[below(NINT)];
        if (rnd() & 1) put_le(d + at, w, v); else put_be(d + at, w, v);
        break;
    case 5: case 6:   /* nudge a length / count field: +-1..35 at width 1/2/4 */
        w = 1 << below(3);
        if (*n < (size_t)w) break;
        at = below((uint32_t)(*n - w + 1));
        {
            int64_t delta = (int64_t)(1 + below(35)) * ((rnd() & 1) ? 1 : -1);
            int be = w > 1 && (rnd() & 1);
            v = be ? get_be(d + at, w) : get_le(d + at, w);
            v += (uint64_t)delta;
            if (be) put_be(d + at, w, v); else put_le(d + at, w, v);
        }
        break;
    case 7:   /* a length relative to the input: n, n - at, +-1 */
        w = 1 << below(3);
        if (*n < (size_t)w) break;
        at = below((uint32_t)(*n - w + 1));
        v = (rnd() & 1) ? (uint64_t)*n : (uint64_t)(*n - at - w);
        v += (uint64_t)(int64_t)((int)below(3) - 1);
        if (rnd() & 1) put_le(d + at, w, v); else put_be(d + at, w, v);
        break;
    case 8:   /* insert random bytes, or a run of one byte */
        at = below((uint32_t)*n + 1);
        k = 1 + below((rnd() & 3) ? 16 : 256);
        k = (size_t)insert_bytes(d, n, cap, at, NULL, k);
        if (rnd() & 1) { size_t i; for (i = 0; i < k; i++) d[at + i] = (uint8_t)rnd(); }
        else memset(d + at, (rnd() & 1) ? (int)(rnd() & 0xFF) : 0, k);
        break;
    case 9:   /* delete a range */
        if (*n < 2) break;
        at = below((uint32_t)*n);
        k = 1 + below((uint32_t)((*n - at) < 64 ? (*n - at) : 64));
        memmove(d + at, d + at + k, *n - at - k);
        *n -= k;
        break;
    case 10:  /* copy a chunk of itself elsewhere (overwrite or insert) */
        if (*n < 2) break;
        {
            size_t src = below((uint32_t)*n), len = 1 + below((uint32_t)((*n - src) < 128 ? (*n - src) : 128));
            uint8_t tmp[128];
            memcpy(tmp, d + src, len);
            at = below((uint32_t)*n + 1);
            if (rnd() & 1) insert_bytes(d, n, cap, at, tmp, len);
            else { if (at + len > *n) len = *n - at; memcpy(d + at, tmp, len); }
        }
        break;
    case 11:  /* splice: a chunk of another corpus entry */
        if (s_ncorpus) {
            const Blob *o = &s_corpus[below((uint32_t)s_ncorpus)];
            size_t src, len;
            if (!o->n) break;
            src = below((uint32_t)o->n);
            len = 1 + below((uint32_t)(o->n - src));
            at = below((uint32_t)*n + 1);
            if (rnd() & 1) { if (at + len > cap) len = cap - at; memcpy(d + at, o->d + src, len); if (at + len > *n) *n = at + len; }
            else insert_bytes(d, n, cap, at, o->d + src, len);
        }
        break;
    case 12: case 13:   /* a dictionary word */
        if (s_ntok) {
            const Blob *t = &s_tok[below((uint32_t)s_ntok)];
            at = below((uint32_t)*n + 1);
            if (rnd() & 1) insert_bytes(d, n, cap, at, t->d, t->n);
            else { size_t len = t->n; if (at + len > cap) len = cap - at; memcpy(d + at, t->d, len); if (at + len > *n) *n = at + len; }
        }
        break;
    case 14:  /* cut short */
        if (*n) *n = below((uint32_t)*n);
        break;
    }
}

/* ------------------------------------------------------------------ minimizing (child processes) */
static int child_crashes(const char *self, const uint8_t *d, size_t n, const char *tmp)
{
    char cmd[3 * MAX_PATH];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 0;
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    fwrite(d, 1, n, f);
    fclose(f);
    snprintf(cmd, sizeof cmd, "\"%s\" -q -o \"%s\\min_scratch\" \"%s\"", self, s_crashDir, tmp);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = INVALID_HANDLE_VALUE;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 0;
    if (WaitForSingleObject(pi.hProcess, 20000) == WAIT_TIMEOUT) { TerminateProcess(pi.hProcess, 4); code = 4; }
    else GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code != 0;
}

static int minimize(const char *path)
{
    char self[MAX_PATH], tmp[MAX_PATH], out[MAX_PATH];
    uint8_t *d, *t;
    size_t n, chunk;
    long len;
    int runs = 0;
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot read %s\n", path); return 1; }
    fseek(f, 0, SEEK_END); len = ftell(f); fseek(f, 0, SEEK_SET);
    d = (uint8_t *)malloc((size_t)len + 1); t = (uint8_t *)malloc((size_t)len + 1);
    n = fread(d, 1, (size_t)len, f);
    fclose(f);
    GetModuleFileNameA(NULL, self, sizeof self);
    snprintf(tmp, sizeof tmp, "%s.try", path);
    snprintf(out, sizeof out, "%s.min", path);
    if (!child_crashes(self, d, n, tmp)) { fprintf(stderr, "%s does not crash; nothing to minimize\n", path); DeleteFileA(tmp); return 1; }
    for (chunk = n / 2; chunk >= 1 && runs < 4000; chunk /= 2) {
        size_t at = 0;
        while (at < n && runs < 4000) {
            size_t k = chunk < n - at ? chunk : n - at;
            memcpy(t, d, at);
            memcpy(t + at, d + at + k, n - at - k);
            runs++;
            if (child_crashes(self, t, n - k, tmp)) { memcpy(d, t, n - k); n -= k; }
            else at += k;
        }
        if (chunk == 1) break;
    }
    /* then simplify bytes to zero where the crash stays */
    {
        size_t i;
        for (i = 0; i < n && runs < 6000; i++) {
            uint8_t keep = d[i];
            if (!keep) continue;
            d[i] = 0;
            runs++;
            if (!child_crashes(self, d, n, tmp)) d[i] = keep;
        }
    }
    DeleteFileA(tmp);
    if ((f = fopen(out, "wb")) != NULL) { fwrite(d, 1, n, f); fclose(f); }
    printf("minimized %s: %ld -> %u bytes (%d runs), %s\n", path, len, (unsigned)n, runs, out);
    free(d); free(t);
    return 0;
}

/* ------------------------------------------------------------------ main */
static uint8_t *read_file(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *d;
    long len;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); len = ftell(f); fseek(f, 0, SEEK_SET);
    d = (uint8_t *)malloc((size_t)len + 1);
    *n = d ? fread(d, 1, (size_t)len, f) : 0;
    fclose(f);
    return d;
}

int main(int argc, char **argv)
{
    double seconds = 5.0;
    uint64_t iters = 0, done = 0, newCov = 0;
    int i, nfiles = 0, minimizeIt = 0;
    const char *files[64];
    ULONGLONG t0;
    uint8_t *work;
    unsigned long seed = 1;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) iters = _strtoui64(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) seed = strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) snprintf(s_crashDir, sizeof s_crashDir, "%s", argv[++i]);
        else if (!strcmp(argv[i], "-hang") && i + 1 < argc) s_hangMs = (DWORD)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-q")) s_quiet = 1;
        else if (!strcmp(argv[i], "-min")) minimizeIt = 1;
        else if (nfiles < 64) files[nfiles++] = argv[i];
    }
    s_rng = 0x9E3779B97F4A7C15ull ^ ((uint64_t)seed * 0xD1B54A32D192ED03ull);
    if (!s_rng) s_rng = 1;
    if (s_quiet) SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, on_abort);
    SetUnhandledExceptionFilter(on_unhandled);
#ifdef __SANITIZE_ADDRESS__
    __asan_set_death_callback(on_asan_death);
#else
    _RTC_SetErrorFuncW(on_rtc);
#endif
#ifdef FUZZ_COVERAGE
    s_ncounters = (size_t)(&__sancov$8bitCountersEnd - &__sancov$8bitCountersStart);
    s_virgin = (uint8_t *)calloc(s_ncounters ? s_ncounters : 1, 1);
#endif
    if (minimizeIt) {
        if (!nfiles) { fprintf(stderr, "usage: -min file\n"); return 1; }
        fuzz_init();
        return minimize(files[0]);
    }
    fuzz_init();
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);

    if (nfiles) {   /* reproduce */
        for (i = 0; i < nfiles; i++) {
            size_t n;
            uint8_t *d = read_file(files[i], &n);
            if (!d) { fprintf(stderr, "cannot read %s\n", files[i]); continue; }
            run_input(d, n);
            free(d);
            if (!s_quiet) printf("%s: %s ran without a crash\n", fuzz_name(), files[i]);
        }
        return 0;
    }

    if (!s_ncorpus) fuzz_seed("", 0);
    {   /* the seeds once each, as they are (their coverage is the start) */
        int n0 = s_ncorpus;
        for (i = 0; i < n0; i++) { run_input(s_corpus[i].d, s_corpus[i].n); done++; }
    }
    work = (uint8_t *)malloc(s_max + 64);
    t0 = GetTickCount64();
    for (;;) {
        const Blob *b;
        size_t n;
        int k, rounds;
        if (iters ? done >= iters : (GetTickCount64() - t0) >= (ULONGLONG)(seconds * 1000.0)) break;
        b = &s_corpus[(rnd() & 3) ? below((uint32_t)s_ncorpus) : (uint32_t)(s_ncorpus - 1 - (int)below((uint32_t)(s_ncorpus < 16 ? s_ncorpus : 16)))];
        n = b->n < s_max ? b->n : s_max;
        memcpy(work, b->d, n);
        rounds = 1 << below(4);
        for (k = 0; k < rounds; k++) mutate_once(work, &n, s_max);
        if (s_fixup) s_fixup(work, &n, s_max);
        if (run_input(work, n) && s_ncorpus < 20000 && s_corpusBytes < (256u << 20)) { fuzz_seed(work, n); newCov++; }
        done++;
    }
    {
        size_t hit = 0, j;
        for (j = 0; j < s_ncounters; j++) hit += s_virgin[j] != 0;
        printf("fuzz %-14s %10llu inputs in %5.1f s  corpus %5d (+%llu)  edges %u/%u  no crash\n", fuzz_name(),
               (unsigned long long)done, (double)(GetTickCount64() - t0) / 1000.0, s_ncorpus, (unsigned long long)newCov,
               (unsigned)hit, (unsigned)s_ncounters);
    }
    return 0;
}
