/* RF4S online multiplayer: host-authoritative state sync.
 *
 * Every PC runs its own game. Each player's character is the normal player (slot 0) on their own PC,
 * so menus, the HUD, the camera and maps are local. What must agree is replicated:
 *   - the shared world (flags, calendar, gold, storage, farm, NPCs...) as memory-region deltas
 *     (state_sync.c), with the host as the ordering point;
 *   - each player's position and animation, shown as a puppet on PCs that are on the same map (puppet.c);
 *   - the guest's own character (record, skills, items) is uploaded to the host, which keeps it in the
 *     per-slot sidecar rf4_sNN_mp.sav (sidecar.c) when it saves.
 * The guest's storage is redirected to a copy of the host's save folder, received when it joins.
 * See DESIGN.md section 2. Every RF4S.exe address lives in rf4s.h and is documented in DESIGN.md section 15. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"
#include "sidecar.h"
#include "net.h"
#include "state_sync.h"
#include "state_regions.h"
#include "puppet.h"
#include "sleep.h"
#include "proto.h"
#include "options.h"
#include "savenag.h"   /* netsave: the host's save reminder */
#include "overlay.h"
#include "pvp.h"
#include "locks.h"
#include "world.h"
#include "hud.h"
#include "vitals.h"
#include "clock_logic.h"
#include "events.h"
#include "upnp.h"
#include "companions.h"
#include "bodysfx.h"   /* the other players' body sounds and fishing lure */
#include "charmodel.h"
#include "savepack.h"
#include "quickjoin.h"
#include "joinwin.h"
#include "scriptsync.h"
#include "sharedfiles.h"
#include "apsession.h"
#include "emotes.h"
#include "chat.h"
#include "grounditems.h"
#include "monspawn.h"
#include "barnsync.h"
#include "desync.h"
int  chests_install(void);   /* chests.c */
void chests_tick(void);
void chests_on_message(int from, const uint8_t *msg, int len);
#include "requests.h"
#include "version.h"
#include "fault.h"
#include "fault_logic.h"
#include "crashdump.h"
#include "sessrep.h"
#include "pad.h"
#include "stats.h"
#include "mapreveal.h"   /* mapreveal: shared map reveal */
#include "noescape.h"
#include "joinauth.h"   /* joinapprove: the host's approval and the session password */
#include "netguard.h"   /* secgame: NG_LOG_LIMITED */
#include "relaybudget.h"   /* secrelay: what one guest may make the host handle and pass on */

uint8_t *g_base;

/* ------------------------------------------------------------------ log / config */

static FILE *s_log;
static char  s_dir[MAX_PATH];
static char  s_logName[64];            /* rf4mp\logs\rf4mp_host.log, ... (the F9 panel's "please send the logs") */
static CRITICAL_SECTION s_logLock;
static int   s_installCapture;         /* mp_init's install runs: lines saying something is off are listed (fault guard) */
static void  fault_capture(const char *line);

/* The game's time on the minute's "clock:" line: day, hour:minute and whether the clock runs (calendar work
 * +60) or is held by a story stop (scene context +0x74 0x10000). Read-only, any thread. */
#define LOG_MAX_BYTES (8u << 20)   /* a log stops here (one line says so): a loop cannot fill the disk */
static void log_game_time(char *b, size_t n)
{
    b[0] = 0;
    __try {
        uint8_t *task = RF4V(uint8_t *, 0xE96008), *w = task ? *(uint8_t **)(task + 0xB0) : NULL;   /* g_calendarTask, work */
        uint32_t ctx74 = *(uint32_t *)((uint8_t *)RF4(0xE3CB10) + 0x74);                             /* g_currentSceneContext */
        if (w) snprintf(b, n, "; game y%u s%u d%u %u:%02u, clock %s%s", *(uint32_t *)(w + 20), *(uint32_t *)(w + 16),
                        *(uint32_t *)(w + 12) + 1, *(uint32_t *)(w + 8), *(uint32_t *)(w + 4), w[60] ? "runs" : "stopped",
                        (ctx74 & 0x10000) ? " (story stop)" : "");
    } __except (EXCEPTION_EXECUTE_HANDLER) { b[0] = 0; }
}

void mp_log(const char *fmt, ...)
{
    va_list ap;
    static DWORD clockAt;   /* the last "clock:" line (sessrep.c, DESIGN.md section 16b): at the start and every 60 s */
    static int clockOnce;
    static unsigned long bytes;
    static int full;
    DWORD now;
    if (!s_log) return;
    EnterCriticalSection(&s_logLock);   /* the network thread logs too */
    now = GetTickCount();
    if (full) { LeaveCriticalSection(&s_logLock); return; }
    if (!clockOnce || now - clockAt >= 60000) {   /* the wall clock for this [ms] (tools/sessionlog.py aligns on it) */
        char c[96], g[96];
        clockOnce = 1;
        clockAt = now;
        sessrep_clock(c, sizeof c);
        log_game_time(g, sizeof g);
        bytes += (unsigned long)fprintf(s_log, "[%6lu] %s%s\n", (unsigned long)(now % 1000000), c, g);
    }
    bytes += (unsigned long)fprintf(s_log, "[%6lu] ", (unsigned long)(now % 1000000));
    va_start(ap, fmt);
    bytes += (unsigned long)vfprintf(s_log, fmt, ap);
    va_end(ap);
    fputc('\n', s_log);
    if (++bytes > LOG_MAX_BYTES) {
        fprintf(s_log, "[%6lu] log full (%u MB): nothing more is written this run\n", (unsigned long)(now % 1000000), LOG_MAX_BYTES >> 20);
        full = 1;
    }
    fflush(s_log);
    LeaveCriticalSection(&s_logLock);
    {
        char line[300];
        va_start(ap, fmt);
        vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        line[sizeof line - 1] = 0;
        if (s_installCapture) fault_capture(line);
        sessrep_line(line);   /* the session summary's counters (sessrep.c) */
    }
}

enum { MODE_OFF, MODE_HOST, MODE_GUEST, MODE_LOCAL };   /* LOCAL: one game, own state echoed back as a puppet */

static struct {
    int  mode;
    char host[128];
    int  port;
    char storage[MAX_PATH];  /* optional: use this folder instead of %APPDATA% (testing on copies) */
    char share_folders[512]; /* host: folders under Bundle whose files the guests load (sharedfiles.c) */
    uint64_t guest_id;       /* this PC's player identity in sidecar records (generated once) */
    int  sync_every;         /* ticks between region-delta messages */
    int  upnp;               /* host: ask the router to forward the port */
    int  guest_slot;         /* guest: 1, or 2..4 for more guest games on the same PC (own identity, folder, log) */
    int  join_retry;         /* guest whose boot join failed: seconds between automatic tries at the title (0 = off) */
    int  link_timeout;       /* seconds a silent link is kept before it counts as gone (net.c, short drops) */
} cfg;
static char s_guestSub[16] = "guest";    /* <game>\rf4mp\<this>: the guest's copy of the host's files */

/* RF4MP_<KEY> environment variables override the ini. */
static void cfg_str(const char *key, const char *def, char *out, DWORD n, const char *ini)
{
    char env[64];
    snprintf(env, sizeof env, "RF4MP_%s", key);
    _strupr(env);
    if (GetEnvironmentVariableA(env, out, n)) return;
    GetPrivateProfileStringA("mp", key, def, out, n, ini);
}

static int cfg_int(const char *key, int def, const char *ini)
{
    char buf[32], d[32];
    snprintf(d, sizeof d, "%d", def);
    cfg_str(key, d, buf, sizeof buf, ini);
    return atoi(buf);
}

/* Every log is in <game>\rf4mp\logs: this run's rf4mp_<role>.log, and the last LOG_KEEP runs of this role
 * (rf4mp_host-1.log is the previous run, -2 the one before), so a bug report after the game was started again
 * still has its log. Builds before 2026-10-22 wrote the current log next to RF4S.exe: such a leftover moves
 * into the folder first (and so becomes -1 below) unless that role already has a log there. */
#define LOG_KEEP 5
static void keep_old_logs(const char *dir, const char *path, const char *role)
{
    char from[MAX_PATH], to[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE f;
    int i;
    snprintf(from, sizeof from, "%s\\rf4mp_*.log", s_dir);
    if ((f = FindFirstFileA(from, &fd)) != INVALID_HANDLE_VALUE) {
        do {
            snprintf(from, sizeof from, "%s\\%s", s_dir, fd.cFileName);
            snprintf(to, sizeof to, "%s\\%s", dir, fd.cFileName);
            MoveFileExA(from, to, 0);   /* no replace: a log already in the folder is newer */
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;
    for (i = LOG_KEEP - 1; i >= 1; i--) {
        snprintf(from, sizeof from, "%s\\rf4mp_%s-%d.log", dir, role, i);
        snprintf(to, sizeof to, "%s\\rf4mp_%s-%d.log", dir, role, i + 1);
        MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
    }
    snprintf(to, sizeof to, "%s\\rf4mp_%s-1.log", dir, role);
    MoveFileExA(path, to, MOVEFILE_REPLACE_EXISTING);
}

/* Several guest games on one PC (2026-10-22): each holds a named mutex for its guest number while it runs
 * ("Local\rf4mp-guest-<game folder hash>-<n>"). A guest game whose number is taken by one that is running
 * takes the next free one (up to 4), so a second start of the launcher or of rf4mp_guest.bat is guest 2 with
 * its own identity, files and log; its name gets " 2" (RF4MP_NAME, read by hud_init) unless one was given. */
static HANDLE s_slotMutex;
static void claim_guest_slot(const char *ini)
{
    uint32_t h = 2166136261u;
    const char *c;
    char name[96];
    int want = cfg.guest_slot, n;
    for (c = s_dir; *c; c++) h = (h ^ (uint8_t)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c)) * 16777619u;
    for (n = want; n <= 4; n++) {
        HANDLE m;
        snprintf(name, sizeof name, "Local\\rf4mp-guest-%08X-%d", h, n);
        m = CreateMutexA(NULL, FALSE, name);
        if (m && GetLastError() != ERROR_ALREADY_EXISTS) { s_slotMutex = m; break; }
        if (m) CloseHandle(m);
    }
    if (n > 4) return;   /* all taken: keep the configured one (logged as a duplicate by the host) */
    if (n != want) {
        char nm[64], env[8];
        cfg.guest_slot = n;
        if (!GetEnvironmentVariableA("RF4MP_NAME", env, sizeof env)) {
            GetPrivateProfileStringA("mp", "name", "", nm, sizeof nm, ini);
            if (nm[0]) {
                char full[80];
                snprintf(full, sizeof full, "%.60s %d", nm, n);
                SetEnvironmentVariableA("RF4MP_NAME", full);
            }
        }
    }
}

static void load_config(void)
{
    char ini[MAX_PATH], buf[64], id[32];
    snprintf(ini, sizeof ini, "%s\\rf4mp.ini", s_dir);
    cfg_str("mode", "off", buf, sizeof buf, ini);
    cfg.mode = !_stricmp(buf, "host") ? MODE_HOST : !_stricmp(buf, "guest") ? MODE_GUEST
             : !_stricmp(buf, "local") ? MODE_LOCAL : MODE_OFF;
    cfg_str("host", "127.0.0.1", cfg.host, sizeof cfg.host, ini);
    cfg.port = cfg_int("port", 47774, ini);
    cfg_str("storage", "", cfg.storage, sizeof cfg.storage, ini);
    cfg_str("share_folders", "mods\\archipelago", cfg.share_folders, sizeof cfg.share_folders, ini);
    cfg.sync_every = cfg_int("sync_every", 6, ini);
    cfg.upnp = cfg_int("upnp", 1, ini);
    cfg.join_retry = cfg_int("join_retry", 20, ini);
    cfg.link_timeout = cfg_int("link_timeout", 90, ini);
    if (cfg.link_timeout < 10) cfg.link_timeout = 10; else if (cfg.link_timeout > 600) cfg.link_timeout = 600;
    if (cfg.join_retry < 0) cfg.join_retry = 0; else if (cfg.join_retry && cfg.join_retry < 5) cfg.join_retry = 5;
    {   /* NAT traversal (net.c, DESIGN §4): STUN is asked only by a host and by a guest whose host= is a join code */
        char stun[128], relay[128];
        cfg_str("stun", NET_DEFAULT_STUN, stun, sizeof stun, ini);
        cfg_str("relay", "", relay, sizeof relay, ini);
        net_set_nat(stun, relay);
    }
    if (cfg.sync_every < 1) cfg.sync_every = 1;
    /* guest_slot 2..4 (RF4MP_GUEST_SLOT, set by "Start guest N (same PC).bat"): another guest game on this
     * PC. It keeps its own identity (guest_id_N: one ini is shared by every game here, and the host drops an
     * older link of the same id), its own copy of the host's files (rf4mp\guestN) and its own log. */
    cfg.guest_slot = cfg_int("guest_slot", 1, ini);
    if (cfg.guest_slot < 1 || cfg.guest_slot > 4) cfg.guest_slot = 1;
    if (cfg.mode == MODE_GUEST) claim_guest_slot(ini);   /* another guest game here already has it: the next free one */
    if (cfg.guest_slot > 1) snprintf(s_guestSub, sizeof s_guestSub, "guest%d", cfg.guest_slot);
    {
        char key[16];
        snprintf(key, sizeof key, cfg.guest_slot > 1 ? "guest_id_%d" : "guest_id", cfg.guest_slot);
        cfg_str(key, "", id, sizeof id, ini);
        cfg.guest_id = _strtoui64(id, NULL, 16);
    if (!cfg.guest_id) {   /* first run: make one and keep it */
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        cfg.guest_id = ((uint64_t)GetTickCount() << 32) ^ (uint64_t)q.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 16);
        cfg.guest_id |= 1;
        snprintf(id, sizeof id, "%016llX", (unsigned long long)cfg.guest_id);
        WritePrivateProfileStringA("mp", key, id, ini);
    }
    }
}

/* ------------------------------------------------------------------ hooking */

/* The hook thunks' pool: one 4 KB page ran out on a guest (2026-10-22: "hook ...: no thunk memory", the
 * portrait layout and two bed hooks off); 64 KB, one allocation granule. */
#define THUNK_POOL 0x10000

/* Allocate executable memory within +-2 GB of the image so a rel32 call can reach it. */
static uint8_t *alloc_near(uint8_t *target)
{
    SYSTEM_INFO si;
    uintptr_t addr, lo;
    GetSystemInfo(&si);
    addr = ((uintptr_t)target & ~(uintptr_t)0xFFFF) - 0x10000;
    lo = (uintptr_t)target > 0x70000000 ? (uintptr_t)target - 0x70000000 : 0x10000;
    for (; addr > lo; addr -= si.dwAllocationGranularity) {
        void *p = VirtualAlloc((void *)addr, THUNK_POOL, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (p) return (uint8_t *)p;
    }
    return NULL;
}

static uint8_t *s_thunks;
static int      s_thunkUsed;

uint8_t *exec_alloc(int size)
{
    uint8_t *p;
    if (!s_thunks && !(s_thunks = alloc_near(g_base))) return NULL;
    size = (size + 15) & ~15;
    if (s_thunkUsed + size > THUNK_POOL) return NULL;
    p = s_thunks + s_thunkUsed;
    s_thunkUsed += size;
    return p;
}

/* jmp [rip+0] ; dq dest */
static uint8_t *make_thunk(void *dest)
{
    uint8_t *t = exec_alloc(16);
    if (!t) return NULL;
    t[0] = 0xFF; t[1] = 0x25; *(uint32_t *)(t + 2) = 0;
    *(uint64_t *)(t + 6) = (uint64_t)dest;
    return t;
}

/* Every code range the mod wrote (write_code: hook_call, patch_bytes, the title boot hook; fixes.c's frame
 * limiter marks its own), so the Archipelago session (apsession.c) never patches over one. A full table
 * answers "owned" for everything: unknown is refused. */
#define OWNED_MAX 1024
static struct { uint32_t rva; int n; } s_owned[OWNED_MAX];
static int s_ownedN;
void mp_code_mark(uint32_t rva, int n)
{
    if (s_ownedN < OWNED_MAX) { s_owned[s_ownedN].rva = rva; s_owned[s_ownedN].n = n; }
    if (s_ownedN <= OWNED_MAX) s_ownedN++;
}
int mp_code_owned(uint32_t rva, int n)
{
    int i;
    if (s_ownedN > OWNED_MAX) return 1;
    for (i = 0; i < s_ownedN; i++) if (rva < s_owned[i].rva + (uint32_t)s_owned[i].n && s_owned[i].rva < rva + (uint32_t)n) return 1;
    return 0;
}

static void write_code(uint8_t *site, const void *bytes, int n)
{
    DWORD old;
    mp_code_mark((uint32_t)(site - g_base), n);
    VirtualProtect(site, n, PAGE_EXECUTE_READWRITE, &old);
    memcpy(site, bytes, n);
    VirtualProtect(site, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, n);
}

/* Redirect an E8 rel32 call or E9 rel32 tail jump. Refuses if the site does not target `expected`. */
int hook_call(uint32_t siteRva, uint32_t expectedRva, void *dest)
{
    uint8_t *site = g_base + siteRva, *thunk;
    int32_t rel;
    if (site[0] != 0xE8 && site[0] != 0xE9) { mp_log("hook %X: not a call/jmp (%02X)", siteRva, site[0]); return 0; }
    rel = *(int32_t *)(site + 1);
    if (site + 5 + rel != g_base + expectedRva) {
        mp_log("hook %X: calls +%llX, expected +%X", siteRva,
               (unsigned long long)(site + 5 + rel - g_base), expectedRva);
        return 0;
    }
    if (!(thunk = make_thunk(dest))) { mp_log("hook %X: no thunk memory", siteRva); return 0; }
    rel = (int32_t)(thunk - (site + 5));
    write_code(site + 1, &rel, 4);
    return 1;
}

/* Overwrite code bytes after checking the original bytes. */
int patch_bytes(uint32_t rva, const uint8_t *expect, const uint8_t *with, int n, const char *what)
{
    uint8_t *site = g_base + rva;
    if (memcmp(site, expect, n)) { mp_log("patch %s at +%X: unexpected bytes; skipped", what, rva); return 0; }
    write_code(site, with, n);
    mp_log("patched %s at +%X", what, rva);
    return 1;
}

/* Replace an entry of RF4S.exe's import address table. Returns the original function. */
static void *hook_import(const char *dll, const char *func, void *dest)
{
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew);
    IMAGE_DATA_DIRECTORY *dd = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(g_base + dd->VirtualAddress);
    for (; d->Name; d++) {
        IMAGE_THUNK_DATA *names, *iat;
        if (_stricmp((const char *)(g_base + d->Name), dll)) continue;
        names = (IMAGE_THUNK_DATA *)(g_base + d->OriginalFirstThunk);
        iat = (IMAGE_THUNK_DATA *)(g_base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            IMAGE_IMPORT_BY_NAME *ibn;
            void *orig;
            DWORD old;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            ibn = (IMAGE_IMPORT_BY_NAME *)(g_base + names->u1.AddressOfData);
            if (strcmp((const char *)ibn->Name, func)) continue;
            orig = (void *)iat->u1.Function;
            VirtualProtect(&iat->u1.Function, 8, PAGE_READWRITE, &old);
            iat->u1.Function = (ULONGLONG)dest;
            VirtualProtect(&iat->u1.Function, 8, old, &old);
            return orig;
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ game state helpers */

static void **party(void) { return (void **)RF4(RVA_g_playerActor); }

static int in_field(void)
{
    uint32_t f = RF4V(uint32_t, RVA_g_globalGameStateFlags);
    return RF4V(void *, RVA_g_currentMapTask) && !RF4V(void *, RVA_g_currentScene) && !(f & GSF_FADE)
        && party()[0];
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--) { h ^= *b++; h *= 0x100000001B3ull; }
    return h;
}

static int key_down(int vk)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId() && (GetAsyncKeyState(vk) & 0x8000);
}

static void set_title(const char *text)
{
    HWND w = NULL;
    DWORD pid;
    while ((w = FindWindowExA(NULL, w, NULL, NULL)))
        if (GetWindowThreadProcessId(w, &pid) && pid == GetCurrentProcessId() && IsWindowVisible(w)) {
            SetWindowTextA(w, text);
            return;
        }
}

/* ------------------------------------------------------------------ fault guard */

/* Each subsystem's per-frame call runs inside a guard: a fault is reported (mp_fault_report: log, warning
 * toast, F9 Session tab, the other players) and that subsystem is switched off, so a bug in one feature
 * never takes the game down. A subsystem whose state its reset path rebuilds runs again after the next
 * map change or world load, at most FL_RETRIES times a session (k_guard, fault_frame_end).
 * RF4MP_FORCE_FAULT=name[:seconds] (test, default off) faults that subsystem that many seconds (30) after
 * it starts in a world, again after every restart. */
static int  guard_slot(const char *name);
static int  guard_off(int slot);
static void guard_force(int slot);
static int  guard_filter(EXCEPTION_POINTERS *ep, int slot);
static void fault_on_remote(int from, const char *text, int len);   /* M_CHAT with FL_WIRE_MARK */
#define GUARDED(name, call) do { static int g_ = -1; if (g_ < 0) g_ = guard_slot(name); \
    if (!guard_off(g_)) { __try { guard_force(g_); call; } __except (guard_filter(GetExceptionInformation(), g_)) {} } } while (0)

/* ------------------------------------------------------------------ world lifetime */

static volatile LONG s_worldLoaded;    /* a save was applied; cleared when the title boots */
static int      s_arrived;             /* the first arrival after the load has finished: field play */
static int      s_wasArriving;
static uint32_t s_tick;                /* frames since boot (local, not shared) */
static int      s_curSlotFile = -1;    /* save file number (1..40) of the world being played */

#define RVA_g_MonsterFarmTable 0xE98FB0   /* 200 x 36 B, +32 u32 flags (state_regions.h k_monsterTableOwn) */
static int guest_plays_host_world(void);

/* A new game loads no save: Game_BeginNewGame (+0x88790) builds the world with
 * Game_NewGame_InitWorldData (+0x88AA0, called at +0x888A3). Without this the host's new game never
 * counted as a world (world_ready stayed 0 even after its first save): guests were told "waiting for
 * the host to enter a world" and were never synced. The slot is unknown until the first save. */
#define RVA_Game_NewGame_InitWorldData 0x88AA0
#define RVA_NewGameInitCallSite        0x888A3
typedef int64_t (__fastcall *NewGameFn)(void);
static int s_netUp;                    /* (defined below with the session state) */
static int64_t __fastcall new_game_hook(void)
{
    int64_t r = ((NewGameFn)RF4(RVA_Game_NewGame_InitWorldData))();
    s_worldLoaded = 1;
    s_curSlotFile = -1;
    mp_log("frame %u: new game started (no slot until its first save)", s_tick);
    if (cfg.mode == MODE_HOST && s_netUp)
        hud_toast("New game: the other players can join once you save it for the first time.");
    return r;
}

/* rf3BackupLoadDataApply returns a value its callers test: rf3BackupLoadDataBuild tail-jumps into it,
 * and a zero from there means "corrupt slot" to the load menu, which then runs SaveSlot_Clear on the
 * slot's listing in rf4_sys.sav. The hook must pass the return value through unchanged. */
typedef uint64_t (__fastcall *LoadApplyFn)(char isContinue);
static uint64_t __fastcall load_apply_hook(char isContinue)
{
    uint64_t r = ((LoadApplyFn)RF4(RVA_rf3BackupLoadDataApply))(isContinue);
    s_worldLoaded = 1;
    if (guest_plays_host_world()) {   /* the host's save asks to respawn the HOST's companions: not into this party */
        uint8_t *t = (uint8_t *)RF4(RVA_g_MonsterFarmTable);
        int i, n = 0;
        for (i = 0; i < 200; i++) {
            uint32_t *f = (uint32_t *)(t + 36 * i + 32);
            if (*f & 0x900) { *f &= ~0x100900u; n++; }   /* 0x100 in a party, 0x800 respawn as one */
        }
        if (n) mp_log("the host's save had %d monster companion%s out: not added to your party", n, n > 1 ? "s" : "");
    }
    mp_log("frame %u: save applied (continue=%d) -> %llu", s_tick, isContinue, (unsigned long long)r);
    return r;
}

static void track_arrival(void)
{
    int arriving;
    if (!s_worldLoaded) { s_arrived = 0; s_wasArriving = 0; return; }
    if (s_arrived) return;
    arriving = (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_ARRIVING) != 0;
    if (s_wasArriving && !arriving) { s_arrived = 1; mp_log("frame %u: arrived in the world", s_tick); }
    s_wasArriving = arriving;
}

/* ------------------------------------------------------------------ the player's own character */

/* Payload v4 (3,340 B), per player, kept in the sidecar: live stats (stats+0..+27), the 100-byte
 * progression record (stats+416..+515: base stats, level u16 at +440, xp u32 at +444), the 40 skills
 * {u32 level, u32 xp} behind actor+0x138, the active food buff (actor+496, 28 B, and its timer
 * actor+528), outfit (actor+488), gender (actor+568 bit 0x8000000), watering-can charges
 * (ActorInner+1855), the item records of the equipment (11), bag (60) and rune (30) pages of
 * *g_itemDatabase, the wallet (used when gold/materials are not shared) and the Rune Medals.
 * The item in hand is equipment slot 0 (Player_TickConsumeHeldItemAndApplyEffect reads it there).
 * v2 (3,312 B) = v3 without the wallet; v3 (3,328 B) = v4 without the timer and medals. In v2/v3 the
 * 28 bytes at +452 were called "held item"; they are the food buff, restored only with its timer. */
#define GUEST_PAYLOAD_VERSION 6   /* v6 = v5 + this player's own shipping bin */
#define PAYLOAD_V5_BYTES 3340      /* v4 / v5 */
#define SHIP_SLOTS 300
#define PAYLOAD_V2_BYTES 3312
#define PAYLOAD_V3_BYTES 3328
#define ITEM_REC   28                  /* the 28-byte item record at the start of every 48-byte slot */
#define SLOT_SIZE  48
#define PAGE_HDR   24
#define EQUIP_SLOTS 11
#define BAG_SLOTS   60
#define RUNE_SLOTS  30
#pragma pack(push, 1)
typedef struct {
    uint16_t version, bag_slot_count;
    uint8_t  stats_live[28];
    uint8_t  record[100];
    uint8_t  skills[320];
    uint8_t  food_buff[28];                  /* actor +496 */
    uint16_t outfit;
    uint8_t  is_frey;
    uint8_t  watering_can;
    uint8_t  equip[EQUIP_SLOTS][ITEM_REC];   /* 0 carried, 1 weapon/tool, 2 shield, 3 accessory, 4 body, 5 helm, 6 boots, 7..10 spells */
    uint8_t  bag[BAG_SLOTS][ITEM_REC];
    uint8_t  rune[RUNE_SLOTS][ITEM_REC];
    uint32_t wallet[4];                      /* v3: gold, lumber, stone, compost (used when not shared) */
    uint32_t food_timer;                     /* v4: actor +528 */
    uint32_t rune_medals;                    /* v4: rf4_sys.sav +0x2C, this player's own */
    uint32_t fodder;                         /* v5: the barn's fodder bin (*(+0xE9ABE0) +252, u16); v4: 0 */
    uint8_t  ship_bin[SHIP_SLOTS][ITEM_REC]; /* v6: page 9 records (used when the bin is not shared) */
} GuestPayload;
typedef char guest_payload_size_check[(sizeof(GuestPayload) == PAYLOAD_V5_BYTES + SHIP_SLOTS * ITEM_REC) ? 1 : -1];   /* 11,740 B */
#pragma pack(pop)

static uint8_t *item_page(int which)   /* 0 equip, 1 bag, 2 rune */
{
    uint8_t *db = RF4V(uint8_t *, RVA_g_itemDatabase);
    return db ? *(uint8_t **)(db + 8 * which) : NULL;
}

static int capture_self(GuestPayload *g)
{
    uint8_t *actor = (uint8_t *)party()[0], *stats, *skills, *inner, *pe = item_page(0), *pb = item_page(1), *pr = item_page(2);
    int i;
    if (!actor || !pe || !pb || !pr) return 0;
    stats = *(uint8_t **)(actor + ACTOR_STATS); skills = *(uint8_t **)(actor + ACTOR_SKILLS);
    inner = *(uint8_t **)(actor + ACTOR_INNER);
    memset(g, 0, sizeof *g);
    g->version = GUEST_PAYLOAD_VERSION;
    if (stats) { memcpy(g->stats_live, stats, 28); memcpy(g->record, stats + STATS_RECORD, 100); }
    if (skills) memcpy(g->skills, skills, 320);
    memcpy(g->food_buff, actor + ACTOR_FOOD_BUFF, 28);
    g->food_timer = *(uint32_t *)(actor + ACTOR_FOOD_TIMER);
    g->rune_medals = RF4V(uint32_t, RVA_g_runeMedals);
    {
        uint8_t *mng = RF4V(uint8_t *, RVA_g_farmMonsterMng);
        g->fodder = mng ? *(uint16_t *)(mng + FARM_FODDER) : 0;
    }
    {
        uint8_t *bin = item_page(9);
        if (bin) for (i = 0; i < SHIP_SLOTS; i++) memcpy(g->ship_bin[i], bin + PAGE_HDR + SLOT_SIZE * i, ITEM_REC);
    }
    g->outfit = (uint16_t)charmodel_real_outfit(*(uint16_t *)(actor + ACTOR_OUTFIT));
    g->is_frey = (*(uint32_t *)(actor + ACTOR_CONTROL_FLAGS) & 0x8000000) == 0;
    if (inner) g->watering_can = inner[INNER_WATERING_CAN];
    for (i = 0; i < EQUIP_SLOTS; i++) memcpy(g->equip[i], pe + PAGE_HDR + SLOT_SIZE * i, ITEM_REC);
    for (i = 0; i < BAG_SLOTS; i++) memcpy(g->bag[i], pb + PAGE_HDR + SLOT_SIZE * i, ITEM_REC);
    for (i = 0; i < RUNE_SLOTS; i++) memcpy(g->rune[i], pr + PAGE_HDR + SLOT_SIZE * i, ITEM_REC);
    g->bag_slot_count = *(uint16_t *)(pb + 8);
    memcpy(g->wallet, RF4(RVA_g_goldAndMaterials), sizeof g->wallet);
    return 1;
}

/* Puts a payload onto this PC's own player (slot 0). g == NULL: a new guest keeps the host's
 * character as its starting point, minus the bag, the carried item and the spells. */
/* Gold / materials that are not shared are each player's own: put this player's back. */
static void apply_own_wallet(const GuestPayload *g)
{
    uint32_t *w = (uint32_t *)RF4(RVA_g_goldAndMaterials);
    if (!options_get(OPT_SHARED_GOLD)) w[0] = g->wallet[0];
    if (!options_get(OPT_SHARED_MATERIALS)) { w[1] = g->wallet[1]; w[2] = g->wallet[2]; }   /* lumber, stone */
    if (!options_get(OPT_SHARED_SUPPLIES)) {
        uint8_t *mng = RF4V(uint8_t *, RVA_g_farmMonsterMng);
        w[3] = g->wallet[3];                                                     /* compost */
        if (mng && g->version >= 5) *(uint16_t *)(mng + FARM_FODDER) = (uint16_t)(g->fodder > 9999 ? 9999 : g->fodder);
    }
    if (!options_get(OPT_SHARED_BIN)) {   /* this player's own shipping bin (empty for an older record) */
        uint8_t *bin = item_page(9);
        int i;
        if (bin) for (i = 0; i < SHIP_SLOTS; i++)
            if (g->version >= 6) memcpy(bin + PAGE_HDR + SLOT_SIZE * i, g->ship_bin[i], ITEM_REC);
            else memset(bin + PAGE_HDR + SLOT_SIZE * i, 0, ITEM_REC);
    }
}

/* A new guest's progression: what Game_NewGame_InitWorldData (+0x88AA0) gives a new game's player.
 * The save image is zeroed (level 0 = level 1, no XP), then HP, RP and the ATK/DEF/MAT bases (low 24
 * bits) come from archive 14813 +32/+36/+40/+44/+48. The equip flags (outfit bits) are kept. */
#define RVA_nsFileArchive_GetData 0x241D70   /* (id) -> resident data or NULL */
static void new_character_record(void)
{
    uint8_t *rec = (uint8_t *)RF4(RVA_g_playerEquipmentBonus);
    const uint8_t *d = ((const uint8_t *(__fastcall *)(int))RF4(RVA_nsFileArchive_GetData))(14813);
    uint32_t flags = *(uint32_t *)(rec + 32);
    memset(rec, 0, 100);
    *(uint32_t *)(rec + 32) = flags;
    if (!d) { mp_log("new character: base stats unavailable (archive 14813 not loaded)"); return; }
    *(int32_t *)(rec + 0) = *(int32_t *)(rec + 4) = *(const int32_t *)(d + 32);
    *(uint16_t *)(rec + 8) = *(uint16_t *)(rec + 10) = *(const uint16_t *)(d + 36);
    *(uint32_t *)(rec + 12) = *(const uint32_t *)(d + 40) & 0xFFFFFF;
    *(uint32_t *)(rec + 16) = *(const uint32_t *)(d + 44) & 0xFFFFFF;
    *(uint32_t *)(rec + 20) = *(const uint32_t *)(d + 48) & 0xFFFFFF;
    mp_log("new character: level 1, HP %d, RP %u", *(int32_t *)rec, *(uint16_t *)(rec + 8));
}

/* A brand-new guest's weapon: a Broadsword (item 328, rf3ItemList category 15, which
 * EquipInv_GetSlotPtrByCategory +0x453A0 puts in equipment slot 1, header +72), made the way the game
 * makes a fresh item record: Item_PackSlotFields(slot, id, level 0, amount 1) (+0x41C10; the call
 * Game_NewGame_InitWorldData and Item_ApplyCraftLevelRecordToSlot use), which zeroes the 28 bytes
 * and writes id | 1 << 11 at +0. Actor_ReapplyEquipmentAndRecomputeStats then equips it. */
#define RVA_Item_PackSlotFields 0x41C10   /* (Save_Item_t *slot, u16 id, u8 level, u8 amount) */
#define ITEM_BROADSWORD         328
static void give_starting_weapon(uint8_t *rec)
{
    static const uint8_t head[] = { 0x48, 0x89, 0x7C, 0x24, 0x08, 0x33, 0xC0, 0x41, 0x0F, 0xB6, 0xF9, 0x48 };
    if (memcmp(RF4(RVA_Item_PackSlotFields), head, sizeof head)) { mp_log("new character: Item_PackSlotFields differs; no starting weapon"); return; }
    ((void (__fastcall *)(void *, uint16_t, uint8_t, uint8_t))RF4(RVA_Item_PackSlotFields))(rec, ITEM_BROADSWORD, 0, 1);
    mp_log("new character: a Broadsword in the weapon slot");
}

/* The global record (g_playerEquipmentBonus) reaches the live stats only when the player actor is made:
 * Equipment_ApplyBonuses (+0xAE16C) copies it to stats +416..+515 and derives stats +0..+40 from it; the
 * recompute (Actor_ReapplyEquipmentAndRecomputeStats) does not read it. Do the same here, so the loaded
 * player is this PC's level, XP and bases, not the host's (2026-10-30: a level-5 guest came back level 2).
 * Its additive resistance terms (stats +60/+68/+72/+76 from record +460..+466) were added for the old
 * record when the actor was made: move them by the difference. */
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static void record_to_stats(uint8_t *actor, uint8_t *st)
{
    uint8_t *inner = *(uint8_t **)(actor + ACTOR_INNER);
    const uint8_t *rec = (const uint8_t *)RF4(RVA_g_playerEquipmentBonus);
    uint8_t old[100];
    memcpy(old, st + STATS_RECORD, 100);
    memcpy(st + STATS_RECORD, rec, 100);
    *(int32_t *)(st + 0)  = *(int32_t *)(st + 416);
    *(int32_t *)(st + 8)  = *(int32_t *)(st + 420);
    *(int32_t *)(st + 4)  = (int32_t)*(uint16_t *)(st + 424) << 12;
    *(int32_t *)(st + 12) = *(uint16_t *)(st + 426);
    *(int32_t *)(st + 16) = *(int32_t *)(st + 428) & 0xFFFFFF;
    *(int32_t *)(st + 20) = *(int32_t *)(st + 432) & 0xFFFFFF;
    *(int32_t *)(st + 24) = *(int32_t *)(st + 436) & 0xFFFFFF;
    *(int32_t *)(st + 28) = *(uint16_t *)(st + 452);
    *(int32_t *)(st + 32) = *(uint16_t *)(st + 454);
    *(int32_t *)(st + 36) = *(uint16_t *)(st + 456);
    *(int32_t *)(st + 40) = *(uint16_t *)(st + 458);
    *(int32_t *)(st + 60) = clampi(*(int32_t *)(st + 60) + *(uint16_t *)(rec + 44) - *(uint16_t *)(old + 44), 0, 0x4000);
    *(int32_t *)(st + 68) = clampi(*(int32_t *)(st + 68) - *(uint16_t *)(rec + 46) + *(uint16_t *)(old + 46), 0, 4096);
    *(int32_t *)(st + 72) = clampi(*(int32_t *)(st + 72) + (*(uint16_t *)(rec + 48) & 0x3FFF) - (*(uint16_t *)(old + 48) & 0x3FFF), 0, 4096);
    *(int32_t *)(st + 76) = clampi(*(int32_t *)(st + 76) + *(uint16_t *)(rec + 50) - *(uint16_t *)(old + 50), -4096, 4096);
    /* the saved status bits (record +32, low 14 bits: poison, seal, ...) go onto actor +180 for the old
     * record's, and bit 0x4000 is ActorInner +1880 bit 0x80000, as Equipment_ApplyBonuses sets them */
    *(uint32_t *)(actor + 180) = (*(uint32_t *)(actor + 180) & ~(*(uint32_t *)(old + 32) & 0x3FFFu)) | (*(uint32_t *)(rec + 32) & 0x3FFFu);
    if (inner) {
        if (*(uint32_t *)(rec + 32) & 0x4000u) *(uint32_t *)(inner + 1880) |= 0x80000u;
        else *(uint32_t *)(inner + 1880) &= ~0x80000u;
    }
}

/* A guest's own character in the save globals the game reloads the player from. PlayerSetup_PostLoadFinalize
 * (+0x83FC0: a faint's respawn through Game_OnReturnFromCutsceneOrLoad_RelinkAndDispatch +0x8852D, and the
 * world's boot) takes the skills from g_saveBuffer_skillsRoot (Actor_InitSkillArray +0xB23B0), the record
 * from g_playerEquipmentBonus (Equipment_ApplyBonuses) and the watering can's charges from the save body.
 * On a guest those were the host's (its save) or this character as it joined: a faint gave the guest the
 * host's skills and took back the levels of the session. They are written as the game's save build does
 * (rf3BackupSaveDataBuild: Save_SerializePlayerEquipment, the skills, the can), from apply_self and from
 * every calm frame (cache_self). That copy of the host's save is never written to a file. */
#define RVA_Save_SerializePlayerEquipment 0xAE750   /* (actor): live stats -> g_playerEquipmentBonus for the player */
#define RVA_g_saveBuffer_skillsRoot       0xE7825C   /* 40 x {u32 level, u32 xp}; the player's 320 B */
#define RVA_g_saveBody_wateringCanCharges 0xE7292F   /* u8, slot file +0x37 */
static void own_globals(uint8_t *actor)
{
    static const uint8_t head[12] = { 0x8B,0x41,0x10,0x4C,0x8B,0xC1,0x41,0xBB,0x00,0x80,0x00,0x00 };
    static int bad;
    uint8_t *skills, *inner;
    if (cfg.mode != MODE_GUEST || !actor) return;
    if (memcmp(RF4(RVA_Save_SerializePlayerEquipment), head, sizeof head)) {
        if (!bad++) mp_log("guest character: Save_SerializePlayerEquipment differs; a faint can reload the host's skills");
        return;
    }
    ((PreTickFn)RF4(RVA_Save_SerializePlayerEquipment))(actor);
    {   /* it packs actor +488 into the outfit bits 18..23: the real outfit there while a costume is on (charmodel.c) */
        uint32_t bits = ((uint32_t)charmodel_real_outfit(*(uint16_t *)(actor + ACTOR_OUTFIT)) & 0x3F) << 18;
        uint32_t *rec = (uint32_t *)((uint8_t *)RF4(RVA_g_playerEquipmentBonus) + 32);
        uint8_t *st = *(uint8_t **)(actor + ACTOR_STATS);
        *rec = (*rec & ~0xFC0000u) | bits;
        if (st) *(uint32_t *)(st + STATS_RECORD + 32) = (*(uint32_t *)(st + STATS_RECORD + 32) & ~0xFC0000u) | bits;
    }
    if ((skills = *(uint8_t **)(actor + ACTOR_SKILLS)) != NULL) memcpy(RF4(RVA_g_saveBuffer_skillsRoot), skills, 320);
    if ((inner = *(uint8_t **)(actor + ACTOR_INNER)) != NULL) RF4V(uint8_t, RVA_g_saveBody_wateringCanCharges) = inner[INNER_WATERING_CAN];
}

static void apply_self(const GuestPayload *g)
{
    uint8_t *actor = (uint8_t *)party()[0], *stats, *skills, *inner, *pe = item_page(0), *pb = item_page(1), *pr = item_page(2);
    int i;
    if (!actor || !pe || !pb || !pr) return;
    charmodel_suspend();
    stats = *(uint8_t **)(actor + ACTOR_STATS); skills = *(uint8_t **)(actor + ACTOR_SKILLS);
    inner = *(uint8_t **)(actor + ACTOR_INNER);
    for (i = 0; i < EQUIP_SLOTS; i++) {
        uint8_t *rec = pe + PAGE_HDR + SLOT_SIZE * i;
        if (g) memcpy(rec, g->equip[i], ITEM_REC); else if (i == 0 || i >= 7) memset(rec, 0, ITEM_REC);
    }
    for (i = 0; i < BAG_SLOTS; i++) {
        uint8_t *rec = pb + PAGE_HDR + SLOT_SIZE * i;
        if (g) memcpy(rec, g->bag[i], ITEM_REC); else memset(rec, 0, ITEM_REC);
    }
    for (i = 0; i < RUNE_SLOTS; i++) {
        uint8_t *rec = pr + PAGE_HDR + SLOT_SIZE * i;
        if (g) memcpy(rec, g->rune[i], ITEM_REC); else memset(rec, 0, ITEM_REC);
    }
    if (g) {
        if (g->bag_slot_count && g->bag_slot_count <= BAG_SLOTS) *(uint16_t *)(pb + 8) = g->bag_slot_count;
        memcpy(RF4(RVA_g_playerEquipmentBonus), g->record, 100);
        if (stats) record_to_stats(actor, stats);
        if (skills) memcpy(skills, g->skills, 320);
        if (g->version >= 4) {   /* the buff and its timer; Actor_ReapplyEquipmentAndRecomputeStats below adds it */
            memcpy(actor + ACTOR_FOOD_BUFF, g->food_buff, 28);
            *(uint32_t *)(actor + ACTOR_FOOD_TIMER) = g->food_timer;
        } else {                 /* v2/v3 kept the buff without its timer: a zero timer never expires it */
            memset(actor + ACTOR_FOOD_BUFF, 0, 28);
            *(uint32_t *)(actor + ACTOR_FOOD_TIMER) = 0;
        }
        /* Rune Medals are each player's own (passive income of their own clock); on a guest the
         * sys buffer is the host's replica, so its count is the host's until replaced here */
        if (cfg.mode == MODE_GUEST)
            RF4V(uint32_t, RVA_g_runeMedals) = g->version >= 4 ? (g->rune_medals > 20000 ? 20000 : g->rune_medals) : 0;
        *(uint16_t *)(actor + ACTOR_OUTFIT) = g->outfit;
        if (inner) inner[INNER_WATERING_CAN] = g->watering_can;
        if (g->version >= 3) apply_own_wallet(g);
        {   /* Frey or Lest (DESIGN.md section 6): the record's, or in the host's world this PC's own choice
             * ([mp] gender). charmodel.c switches the way the game does it (Player_SetCharacterVariantLestOrFrey);
             * only this PC's player changes, the host's save keeps its own */
            int frey = charmodel_gender_target(actor, g->is_frey);
            if (!charmodel_switch_gender(actor, frey) && frey != ((*(uint32_t *)(actor + ACTOR_CONTROL_FLAGS) & 0x8000000) == 0))
                mp_log("note: your saved character is %s but the model switch is unavailable", frey ? "Frey" : "Lest");
        }
    } else {
        memset(actor + ACTOR_FOOD_BUFF, 0, 28);
        *(uint32_t *)(actor + ACTOR_FOOD_TIMER) = 0;
        if (cfg.mode == MODE_GUEST) {
            RF4V(uint32_t, RVA_g_runeMedals) = 0;   /* not a copy of the host's: medals convert to shared gold */
            new_character_record();                  /* level 1 with no skills, not the host's character */
            if (stats) record_to_stats(actor, stats);
            if (skills) memset(skills, 0, 320);
            give_starting_weapon(pe + PAGE_HDR + SLOT_SIZE * 1);   /* not the host's weapon either */
            charmodel_switch_gender(actor, charmodel_gender_target(actor, -1));   /* Lest or Frey: this PC's choice, else the host's */
        }
    }
    ((PreTickFn)RF4(RVA_Actor_ReapplyEquipmentAndRecomputeStats))(actor);   /* models, quick-slots, stats */
    if (g && stats) memcpy(stats, g->stats_live, 28);                        /* current HP/RP after the recompute */
    else if (stats && cfg.mode == MODE_GUEST) {                              /* a new character: full HP/RP */
        const uint8_t *rec = (const uint8_t *)RF4(RVA_g_playerEquipmentBonus);
        *(int32_t *)(stats + 0) = *(const int32_t *)rec;
        *(int32_t *)(stats + 4) = (int32_t)*(const uint16_t *)(rec + 8) << 12;
    }
    ((PreTickFn)RF4(RVA_Player_PostLoadRefreshEquippedSlots))(actor);       /* HUD icons */
    own_globals(actor);
    charmodel_resume();
}

/* ------------------------------------------------------------------ network messages */

#pragma pack(push, 1)
typedef struct { uint8_t type; uint64_t guestId; GuestPayload p; } MsgPayload;
#pragma pack(pop)

typedef struct {
    int      connected;
    uint64_t guestId;
    int16_t  slotFile;      /* the slot the peer has loaded (-1: at the title) */
    int      synced;        /* host: the peer plays the host's world and has its full snapshot */
    uint8_t  flags;
    uint16_t room;          /* the room its player is in (PuppetState.map) */
    uint32_t place;         /* maze floors: monsters_place_key() of its cell (0 elsewhere) */
    DWORD    lastState;
} Peer;

static Peer     s_peer[MAX_PEERS];

/* secrelay: a log line or toast another player can trigger with every message it sends (DESIGN.md
 * section 21.3). Per call site and player: the first PEER_LOG_BURST go out, then one per PEER_LOG_GAP ms;
 * the next line that goes out says how many were left out. (netguard.h's NG_LOG_LIMITED is one per call
 * site: a flooding guest would hide an honest guest's line there, and a second honest line within 5 s.) */
#define PEER_LOG_BURST 5
#define PEER_LOG_GAP   2000
typedef struct { DWORD at[MAX_PEERS]; uint8_t tok[MAX_PEERS], init[MAX_PEERS]; uint32_t skipped[MAX_PEERS]; } PeerLogGate;
static int peer_log_ok(PeerLogGate *g, int peer, uint32_t *skipped)
{
    DWORD now = GetTickCount();
    if (peer < 0 || peer >= MAX_PEERS) peer = 0;
    if (!g->init[peer]) { g->init[peer] = 1; g->tok[peer] = PEER_LOG_BURST; g->at[peer] = now; }
    if (g->tok[peer] >= PEER_LOG_BURST) g->at[peer] = now;
    else while (g->tok[peer] < PEER_LOG_BURST && now - g->at[peer] >= PEER_LOG_GAP) { g->tok[peer]++; g->at[peer] += PEER_LOG_GAP; }
    if (!g->tok[peer]) { g->skipped[peer]++; return 0; }
    g->tok[peer]--;
    *skipped = g->skipped[peer];
    g->skipped[peer] = 0;
    return 1;
}
#define PEER_LOG(peer, ...) do { static PeerLogGate plg_; uint32_t pls_; if (peer_log_ok(&plg_, (peer), &pls_)) { \
    if (pls_) mp_log("(%u similar line(s) about player %d not logged)", pls_, (peer) + 1); mp_log(__VA_ARGS__); } } while (0)
#define PEER_TOAST(peer, ...) do { static PeerLogGate ptg_; uint32_t pts_; if (peer_log_ok(&ptg_, (peer), &pts_)) hud_toastf(__VA_ARGS__); } while (0)

/* secrelay: the full snapshots a guest's M_LOADED makes the host build and send (up to ~140 KB for a
 * 4-byte message): FULL_BURST at once, then one every FULL_EVERY_MS; a later one waits (the guest stays
 * unsynced and host_check_sync tries again every frame). Honest fulls asked for by the guest: the join,
 * each load, a resync (F9, a world out of step, a link back after 10 s, a lone night's end, desync.c at
 * most every 5 min): seconds apart at the least (a load screen each). The host's own fulls (mornings,
 * the shared-amount switch) do not count. A new link starts full. */
#define FULL_BURST    4
#define FULL_EVERY_MS 5000
static RbBucket s_fullBudget[MAX_PEERS];
static uint8_t  s_fullWaiting[MAX_PEERS];   /* logged that this guest's full waits */
static int      s_me;                  /* my peer index: 0 host, 1..3 guest */
static uint32_t s_exeStamp, s_exeSize;
static int      s_netUp;
static int      s_hostLeft;            /* guest: the host left this session */
static int      s_toTitle;             /* guest: the host left while its world was loaded: go to the title */
static char     s_joinFailed[96];      /* guest: why joining at startup failed ("" = it did not) */
/* A guest whose join at boot failed plays its own saves with the mode off, and can still join from the
 * title (DESIGN.md section 3, "Joining later"): s_lateJoin until a join has switched its save folder. */
static int      s_lateJoin;
static int      s_lateSolo;            /* ... and it loaded a game of its own since: no more automatic tries */
static uint32_t s_lateTry;             /* s_tick of the last try (automatic tries: [mp] join_retry) */
static int      s_lateRefused;         /* the host refused (another mod or game version): no automatic tries */
static uint8_t  s_myFlags;

/* host: the latest character of every guest seen in this world, written into the sidecar on save.
 * 32 x ~11.7 KB; the sidecar holds up to 1 MB (~89 records). */
#define KNOWN_MAX 32
static struct { uint64_t id; GuestPayload p; int have; DWORD seen; } s_known[KNOWN_MAX];

static int guest_connected(uint64_t id)
{
    int i;
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected && s_peer[i].guestId == id) return 1;
    return 0;
}

/* create: when every entry is taken, the least recently uploaded character of a guest that is not
 * connected makes room (lost unless the host saved since that upload; logged). */
static GuestPayload *known_payload(uint64_t id, int create)
{
    int i, old = -1;
    for (i = 0; i < KNOWN_MAX; i++) if (s_known[i].have && s_known[i].id == id) { if (create) s_known[i].seen = GetTickCount(); return &s_known[i].p; }
    if (!create) return NULL;
    for (i = 0; i < KNOWN_MAX; i++) {
        if (!s_known[i].have) { old = i; break; }
        if (!guest_connected(s_known[i].id) && (old < 0 || GetTickCount() - s_known[i].seen > GetTickCount() - s_known[old].seen)) old = i;
    }
    if (old < 0) return NULL;   /* cannot happen: at most 3 guests are connected */
    if (s_known[old].have)
        mp_log("guest characters: %d kept; %016llX's (not connected, %u s since its last upload) makes room", KNOWN_MAX,
               (unsigned long long)s_known[old].id, (unsigned)((GetTickCount() - s_known[old].seen) / 1000));
    s_known[old].id = id; s_known[old].have = 1; s_known[old].seen = GetTickCount();
    return &s_known[old].p;
}

static void send_to(int peer, int reliable, const void *msg, int len)
{
    if (cfg.mode == MODE_HOST && joinauth_host_pending(peer)) return;   /* joinapprove: nothing of the world before the host lets it in */
    if (s_netUp) net_send(peer, reliable, msg, len);
}

/* ------------------------------------------------------------------ save folder (storage redirect) */

/* MageEngine_GetStoragePath (+0x254D90) decides the save folder once and caches it in the engine
 * (+0x1F8): SHGetFolderPathA(CSIDL_APPDATA) + "/Rune Factory 4 Special". Every call into it goes
 * through storage_path_hook. Once the first call has decided, the mod takes the folder the game picked
 * (so a tool that patches the function is followed: an Archipelago client points it at its own save
 * folder) and replaces the cached path for a test copy ([mp] storage) or a joined guest. The guest's
 * folder is <game>\rf4mp\guest\Rune Factory 4 Special, filled with the host's files: it boots, lists
 * and loads exactly what the host has. Its own saves are untouched. */
#define STORAGE_PRODUCT "Rune Factory 4 Special"
#define RVA_MageEngine_GetStoragePath 0x254D90   /* (engine, MFString *out) -> out */
#define ENGINE_STORAGE_PATH           0x1F8      /* MFString: the cached folder */
#define RVA_MFString_ctor_            0x247C60
#define RVA_MFString_dtor_            0x248070
#define RVA_MFString_c_str_           0x248240
#define RVA_MFString_assign           0x248110   /* (dst, src) */
static const uint32_t k_storageSites[] = {   /* every E8 call of MageEngine_GetStoragePath */
    0x24957D, 0x255AAC, 0x25641F, 0x2564ED, 0x25705F, 0x257152, 0x257A97, 0x257B5F,
    0x258174, 0x25823D, 0x25AD5E, 0x25B23C, 0x25B4C3, 0x3C0FFD, 0x3E5D99, 0x3EBD0B,
};
typedef void *(__fastcall *GetStoragePathFn)(void *engine, void *out);
typedef void  (__fastcall *MFStrFn)(void *s, const void *arg);
typedef const char *(__fastcall *MFStrCStrFn)(void *s);
static char s_realStorage[MAX_PATH];     /* the folder this PC's saves are in (the game's choice, or [mp] storage) */
static char s_effStorage[MAX_PATH];      /* the folder the game really uses (guest: the redirected copy) */

static uint8_t *pack_host_saves(int *outLen) { return savepack_build(s_realStorage, M_SAVES, outLen, mp_log); }

/* Guest: write the received files into the redirected folder. */
static int unpack_saves(const char *folder, const uint8_t *buf, int len)
{
    /* savepack_write deletes the folder's rf4_*.sav first: never this PC's own save folder */
    if (!folder[0] || (s_realStorage[0] && !_stricmp(folder, s_realStorage))) { mp_log("the host's saves were not written: %s is this PC's own save folder", folder); return 0; }
    return len >= 5 && buf[0] == M_SAVES && savepack_write(folder, buf, len, mp_log) >= 0;
}

/* Host: decide on a joining guest (runs on the network thread). */
static int accept_guest(int peer, const void *blob, int len, void *reply, int *replyLen)
{
    const JoinBlob *b = (const JoinBlob *)blob;
    JoinReply *r = (JoinReply *)reply;
    int mm;
    memset(r, 0, sizeof *r);
    r->proto = PROTO;
    *replyLen = sizeof *r;
    if (peer == NET_PEER_LEGACY || len < (int)sizeof *b || b->proto != PROTO) {   /* joinapprove: say which side must update (an older guest shows why); netcrypt: a guest without encryption is always older */
        uint32_t gp = len >= 4 ? b->proto : 0;
        if (peer == NET_PEER_LEGACY && gp >= PROTO) gp = PROTO - 1;
        strcpy(r->why, gp && gp < PROTO ? "different mod version: yours is older - update the mod"
                       : gp > PROTO ? "different mod version: yours is newer - the host must update" : "different mod version");
        return 0;
    }
    if (b->exeStamp != s_exeStamp || b->exeSize != s_exeSize) { strcpy(r->why, "different game version"); return 0; }
    r->build = version_id(); memcpy(r->label, version_label(), sizeof r->label);
    if (!version_check(b->build, b->label, b->flags & JF_IGNORE_VERSION, r->why, sizeof r->why, &mm)) {
        if (version_first_refusal(b->guestId)) {   /* once, though the guest resends its CONNECT */
            mp_log("refused %.24s (id %016llX): %s", b->name, (unsigned long long)b->guestId, r->why);
            hud_toastf("%.24s could not join: different mod version", b->name[0] ? b->name : "A player");
        }
        return 0;
    }
    {   /* the same guest again from another address (its game restarted, a new port): the old link is
         * dead or soon will be. Dropped now, its DISCONNECT is handled ahead of this CONNECT, so the
         * old player leaves cleanly instead of standing as a ghost until its 30 s timeout. A different
         * address only: net.c already replaces a reconnect from the same one. With every slot taken
         * net.c asks with peer -1 first: the dropped link's slot is then this guest's (with 3 guests a
         * restarted one was refused as "full" until its old link timed out).
         * joinapprove: only a link that is quiet already (no datagram for NET_QUIET_DROP_MS; a live game
         * pings every 250 ms). The guest id comes in clear, so anyone who learned it could otherwise drop
         * that player's live link; a live one is replaced only by a connection that proves the host's
         * rejoin ticket for that id (joinauth.c decide), and an unproven one is refused. */
        static uint64_t s_linkId[MAX_PEERS];   /* network thread only: the guest id of each accepted link */
        int j;
        for (j = 1; j < MAX_PEERS; j++)
            if (j != peer && s_linkId[j] == b->guestId && net_quiet_ms(j) >= NET_QUIET_DROP_MS && net_drop(j, NET_BYE_REPLACED)) {
                if (peer > 0) mp_log("player %d connected again as player %d; the old link was dropped", j + 1, peer + 1);
                else mp_log("player %d connected again (session full); the old link was dropped", j + 1);
            }
        if (peer > 0 && peer < MAX_PEERS) s_linkId[peer] = b->guestId;
    }
    if (peer <= 0 || peer >= MAX_PEERS) { strcpy(r->why, "the session is full"); return 0; }
    r->accepted = 1;
    r->you = (uint8_t)peer;
    joinauth_host_fill_reply(peer, &r->auth, r->nonce);   /* joinapprove: the password check's nonce, JR_* */
    return 1;   /* the guest id is taken from the CONNECT event's blob on the game thread */
}

void mp_defer_event(const NetEvent *ev);

/* joinapprove: a host of an older protocol refuses with "different mod version" only; say it is the host's */
static void older_host_why(JoinReply *r, int res)
{
    if (res == NET_REJECTED && r->proto && r->proto < PROTO)
        snprintf(r->why, sizeof r->why, "different mod version: the host's is older - the host must update");
}

/* netcrypt (net.c, DESIGN.md section 4 Encryption): the host's identity key is not the one this PC saw at
 * that address before (known_hosts). A warning; the player decides. 1 = trust the new key and join again. */
static int ask_new_host_key(void)
{
    char detail[1200];
    wchar_t w[1200];
    if (net_security(NULL, 0, detail, sizeof detail) != NET_SEC_KEY_CHANGED) return 0;
    if (MultiByteToWideChar(CP_UTF8, 0, detail, -1, w, 1200) <= 0) return 0;
    w[1199] = 0;
    if (MessageBoxW(NULL, w, L"RF4S multiplayer - security warning",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND | MB_TOPMOST) != IDYES) {
        mp_log("netcrypt: the host's identity key changed; the player kept the known one (not joining)");
        return 0;
    }
    mp_log("netcrypt: the host's identity key changed; the player accepts the new one");
    return net_trust_key();
}

/* netcrypt: the transport stopped the join (NET_SECURITY: the host's identity, the session password, an
 * old host or an old join code). Its reason goes into r->why as a refusal's would; returns NET_REJECTED. */
static int security_refusal(JoinReply *r)
{
    char detail[600];
    net_security(r->why, sizeof r->why, detail, sizeof detail);
    mp_log("join: stopped by the encryption handshake: %s", detail);
    return NET_REJECTED;
}

/* Guest, after the first MageEngine_GetStoragePath: connect, then receive the host's save folder and
 * the files it shares (sharedfiles.c). */
static void build_join_blob(JoinBlob *b)   /* the CONNECT blob: at boot and when joining again (rejoin_start) */
{
    memset(b, 0, sizeof *b);
    b->proto = PROTO; b->exeStamp = s_exeStamp; b->exeSize = s_exeSize; b->guestId = cfg.guest_id;
    b->build = version_id(); memcpy(b->label, version_label(), sizeof b->label);
    b->flags = version_ignore() ? JF_IGNORE_VERSION : 0;
    snprintf(b->name, sizeof b->name, "%s", hud_local_name());
}

static int guest_join(const char *folder)
{
    JoinBlob b;
    JoinReply r;
    NetEvent ev;
    int rl = sizeof r, res, savesOk = -1, secBox = 0;
    DWORD start = GetTickCount();
    build_join_blob(&b);
    memset(&r, 0, sizeof r);
    mp_log("guest: connecting to %s:%d", cfg.host, cfg.port);
    {
        char line[160];
        snprintf(line, sizeof line, "Connecting to %s:%d ...", cfg.host, cfg.port);
        joinwin_open(line);
    }
    res = net_connect(cfg.host, (uint16_t)cfg.port, &b, sizeof b, 120000, &r, &rl);
    if (res == NET_SECURITY) {   /* netcrypt: a changed host key asks the player; anything else is a refusal */
        joinwin_close();
        if (ask_new_host_key()) {
            joinwin_open("Connecting to the host (new identity accepted) ...");
            rl = sizeof r;
            memset(&r, 0, sizeof r);
            res = net_connect(cfg.host, (uint16_t)cfg.port, &b, sizeof b, 120000, &r, &rl);
        }
        if (res == NET_SECURITY) {
            secBox = net_security(NULL, 0, NULL, 0) != NET_SEC_KEY_CHANGED;   /* a declined key change was answered already */
            res = security_refusal(&r);
        }
    }
    if (res == NET_OK) joinauth_guest_connected(&r, rl, cfg.guest_id);   /* joinapprove: the password answer */
    older_host_why(&r, res);
    if (res != NET_OK) {
        r.why[63] = 0;
        mp_log(res == NET_REJECTED ? "the host refused: %s" : res == NET_FULL ? "the session is full%s"
               : "could not reach the host%s", res == NET_REJECTED ? r.why : "");
        joinwin_close();
        snprintf(s_joinFailed, sizeof s_joinFailed, "%s", res == NET_REJECTED ? (r.why[0] ? r.why : "the host refused")
                 : res == NET_FULL ? "the session is full" : "the host did not answer");
        if (res == NET_REJECTED && (secBox || !strncmp(r.why, "different", 9))) version_show_refusal(r.why);
        if (res == NET_REJECTED) s_lateRefused = 1;   /* trying again by itself would only be refused again */
        return 0;
    }
    if (r.you < 1 || r.you >= MAX_PEERS) {   /* the player index sizes every per-player table */
        mp_log("the host's reply named player index %u; not joining", r.you);
        joinwin_close();
        net_shutdown();
        strcpy(s_joinFailed, "the host's reply was not understood");
        return 0;
    }
    if (r.build != version_id()) {
        char w[160];
        version_warning(w, sizeof w, r.build, r.label, "you", version_id(), version_label());
        mp_log("%s", w);
        hud_toast(w);
    }
    s_me = r.you;
    s_peer[0].connected = 1;
    s_netUp = 1;
    mp_log("connected as player %d; receiving the host's save folder", s_me + 1);
    joinwin_set("Connected - receiving the host's saves ...");
    for (;;) {   /* the host sends M_OPTIONS, M_SHARELIST, M_SAVES; the files we ask for come after */
        if (net_poll(&ev)) {
            uint8_t t = ev.type == NET_EV_MSG && ev.len > 0 ? ev.data[0] : 0;
            /* 5 minutes from the last message of the join itself (the host's vitals and other unreliable
             * traffic keep coming and must not keep a stuck join alive) */
            if (t == M_OPTIONS || t == M_SHARELIST || t == M_SHAREFILE || t == M_SAVES || t == M_JOINSTATE) start = GetTickCount();
            if (ev.type == NET_EV_DISCONNECT) {
                net_free(ev.data);
                mp_log("the host left while sending its saves");
                strcpy(s_joinFailed, "the host left during the download");
                return 0;
            }
            if (t == M_JOINSTATE) {   /* joinapprove: the host is asked to let this player in, or refused it */
                char why[64];
                int st = joinauth_guest_state(ev.data, ev.len, why, sizeof why);
                net_free(ev.data);
                if (st == JS_WAITING) joinwin_set("Connected - waiting for the host to accept you ...");
                else if (st == JS_ADMITTED) joinwin_set("Accepted - receiving the host's saves ...");
                else if (st == JS_DENIED) {
                    joinwin_close();
                    snprintf(s_joinFailed, sizeof s_joinFailed, "%s", why);
                    s_lateRefused = 1;   /* no automatic tries: they would be refused again or ask the host again */
                    version_show_refusal(why);
                    return 0;
                }
                continue;
            }
            if (t == M_OPTIONS && ev.len >= (int)sizeof(MsgOptions)) {
                options_apply_session_msg(ev.data, ev.len);   /* sent ahead of the saves (hpscale: bits + values) */
                mp_log("host options received (%08X)", ((MsgOptions *)ev.data)->bits);
            } else if (t == M_SHARELIST) {
                sharedfiles_guest_list(ev.data, ev.len);
            } else if (t == M_SHAREFILE) {
                sharedfiles_guest_file(ev.data, ev.len);
            } else if (t == M_APSESSION) {
                apsession_guest_msg(ev.data, ev.len);   /* before the patch bundles are mounted (apsession.c) */
            } else if (t == M_SAVES && savesOk < 0) {
                savesOk = unpack_saves(folder, ev.data, ev.len);
            } else if (savesOk >= 0 && ev.reliable) {
                mp_defer_event(&ev);   /* the game loop's (M_HOSTSTATE, ...): it keeps the data */
                ev.data = NULL;
            }   /* unreliable ones (vitals, positions) are stale by the time the game loop runs: dropped */
            if (ev.data) net_free(ev.data);
            if (savesOk >= 0) {
                int left = sharedfiles_guest_pending();
                char line[96];
                if (!left) return savesOk;
                snprintf(line, sizeof line, "Connected - receiving the host's files (%d left) ...", left);
                joinwin_set(line);
            }
        } else {
            if (GetTickCount() - start > 300000) {
                if (savesOk >= 0) { mp_log("shared files: %d did not arrive within 5 minutes; this PC uses its own", sharedfiles_guest_pending()); return savesOk; }
                mp_log("no save folder within 5 minutes");
                strcpy(s_joinFailed, "the saves did not arrive");
                return 0;
            }
            Sleep(5);
        }
    }
}

/* the engine's cached folder and the caller's copy of it become `folder` */
static void set_storage(uint8_t *engine, void *out, const char *folder)
{
    __declspec(align(16)) uint8_t str[64];
    ((MFStrFn)RF4(RVA_MFString_ctor_))(str, folder);
    ((MFStrFn)RF4(RVA_MFString_assign))(engine + ENGINE_STORAGE_PATH, str);
    ((MFStrFn)RF4(RVA_MFString_assign))(out, str);
    ((MFStrFn)RF4(RVA_MFString_dtor_))(str, NULL);
}

/* After the first MageEngine_GetStoragePath: where this PC's saves are, and the guest's join. */
static void storage_settle(uint8_t *engine, void *out)
{
    char real[MAX_PATH], base[MAX_PATH], folder[MAX_PATH], src[MAX_PATH], dst[MAX_PATH], game[MAX_PATH];
    const char *p = NULL;
    size_t n;
    int res;
    __try { p = ((MFStrCStrFn)RF4(RVA_MFString_c_str_))(engine + ENGINE_STORAGE_PATH); } __except (EXCEPTION_EXECUTE_HANDLER) { p = NULL; }
    snprintf(real, sizeof real, "%s", p ? p : "");
    for (n = 0; real[n]; n++) if (real[n] == '/') real[n] = '\\';
    while ((n = strlen(real)) > 3 && real[n - 1] == '\\') real[n - 1] = 0;
    mp_log("the game's save folder: %s", real);
    snprintf(s_realStorage, sizeof s_realStorage, "%s", real);
    game[0] = 0;
    if (cfg.storage[0]) {   /* explicit base folder (holds "Rune Factory 4 Special"), e.g. a test copy */
        snprintf(s_realStorage, sizeof s_realStorage, "%s\\%s", cfg.storage, STORAGE_PRODUCT);
        CreateDirectoryA(s_realStorage, NULL);
        snprintf(game, sizeof game, "%s/%s", cfg.storage, STORAGE_PRODUCT);
        mp_log("storage base set to %s", cfg.storage);
    }
    strcpy(s_effStorage, s_realStorage);
    if (cfg.mode == MODE_GUEST) {
        snprintf(base, sizeof base, "%s\\rf4mp", s_dir);
        CreateDirectoryA(base, NULL);
        snprintf(base, sizeof base, "%s\\rf4mp\\%s", s_dir, s_guestSub);
        CreateDirectoryA(base, NULL);
        snprintf(folder, sizeof folder, "%s\\%s", base, STORAGE_PRODUCT);
        CreateDirectoryA(folder, NULL);
        res = guest_join(folder);
        joinwin_close();
        if (!res) {
            mp_log("joining failed; starting solo with your own saves");
            sharedfiles_guest_abort();
            if (s_netUp) net_shutdown();
            s_netUp = 0;
            cfg.mode = MODE_OFF;
            s_lateJoin = 1;   /* the title can still join (late_frame); the modules stay set up as a guest's */
        } else {
            /* keep the guest's own display / key settings */
            snprintf(src, sizeof src, "%s\\Settings.plist", s_realStorage);
            snprintf(dst, sizeof dst, "%s\\Settings.plist", folder);
            CopyFileA(src, dst, FALSE);
            strcpy(s_effStorage, folder);
            snprintf(game, sizeof game, "%s/%s", base, STORAGE_PRODUCT);
            mp_log("save folder redirected to %s", folder);
        }
    }
    if (game[0]) {
        /* in the game's own form: MFPath_Join (+0x24B830) turns every '\' into '/', and the data:/
         * mount's root (BundleManager_LoadManifest) must be a prefix of every data:/ path joined
         * onto it. With backslashes left in, no mount took data:/rf4_sys.sav: the boot read failed,
         * the title "formatted" the save data and crashed writing it (2026-10-21). */
        for (n = 0; game[n]; n++) if (game[n] == '\\') game[n] = '/';
        __try { set_storage(engine, out, game); } __except (EXCEPTION_EXECUTE_HANDLER) { mp_log("could not set the save folder; the game uses %s", real); }
        mp_log("save folder for the game: %s", game);
    }
}

static void *__fastcall storage_path_hook(void *engine, void *out)
{
    static int settled, logged;
    void *r = ((GetStoragePathFn)RF4(RVA_MageEngine_GetStoragePath))(engine, out);
    if (logged < 8) {   /* which code asks first, and from which thread (diagnostics) */
        logged++;
        mp_log("save folder asked at +%X (thread %lu)", (uint32_t)((uint8_t *)_ReturnAddress() - g_base - 5), GetCurrentThreadId());
    }
    if (!settled) { settled = 1; storage_settle((uint8_t *)engine, out); }
    return r;
}

static int storage_install(void)
{
    int i, ok = 0, n = (int)(sizeof k_storageSites / sizeof k_storageSites[0]);
    for (i = 0; i < n; i++) ok += hook_call(k_storageSites[i], RVA_MageEngine_GetStoragePath, (void *)storage_path_hook);
    if (ok != n) mp_log("save folder hooks: only %d/%d", ok, n);
    return ok == n;
}

/* ------------------------------------------------------------------ sidecar glue */

static void sidecar_path(char *out, size_t n, int fileNo)
{
    snprintf(out, n, "%s\\rf4_s%02d_mp.sav", s_effStorage[0] ? s_effStorage : ".", fileNo);
}

static int file_no_for_region(unsigned region)
{
    int n = (int)region - 20;                  /* regions 21..40 = slots 0..19 */
    if (n < 1 || n > 20) return -1;
    if (RF4V(uint32_t, RVA_g_saveConfigFlags) & 0x40) n += 20;   /* Newlywed bank: files 21..40 */
    return n;
}

static GuestPayload s_filePayload;     /* guest: this PC's character from the loaded slot's sidecar */
static int      s_haveFilePayload;
static GuestPayload s_hostPayload;     /* guest: a newer copy the host kept in memory */
static int      s_haveHostPayload;
static int      s_selfApplied;         /* guest: the character was put on slot 0 for this load */
static uint32_t s_arrivedAt;

/* rf3BackupLoadJustInit(region) / rf3BackupContinueJustInit(region): remember which file is loaded
 * and read this PC's record from its sidecar. */
typedef uint64_t (__fastcall *RegionFn)(uint64_t region);
static void note_loaded_region(unsigned region)
{
    char path[MAX_PATH];
    uint32_t len = 0;
    int n = file_no_for_region(region);
    if (n < 0) return;
    s_curSlotFile = n;
    s_haveFilePayload = s_haveHostPayload = s_selfApplied = 0;
    if (cfg.mode != MODE_GUEST) return;
    sidecar_path(path, sizeof path, n);
    memset(&s_filePayload, 0, sizeof s_filePayload);
    if (sidecar_load(path, cfg.guest_id, (uint8_t *)&s_filePayload, sizeof s_filePayload, &len)
        && ((len == sizeof s_filePayload && s_filePayload.version == 6) || (len == PAYLOAD_V5_BYTES && (s_filePayload.version == 4 || s_filePayload.version == 5)) || (len == PAYLOAD_V3_BYTES && s_filePayload.version == 3)
            || (len == PAYLOAD_V2_BYTES && s_filePayload.version == 2))) {
        s_haveFilePayload = 1;
        mp_log("slot file %d: your character was found in the sidecar (level %u)", n,
               (unsigned)*(uint16_t *)(s_filePayload.record + (STATS_LEVEL - STATS_RECORD)) + 1);
    } else {
        mp_log("slot file %d: no saved character for you yet (new guest)", n);
    }
}
static uint64_t __fastcall load_just_init_hook(uint64_t region)
{
    note_loaded_region((unsigned)(uint16_t)region);
    return ((RegionFn)RF4(RVA_rf3BackupLoadJustInit))(region);
}
static uint64_t __fastcall continue_just_init_hook(uint64_t region)
{
    note_loaded_region((unsigned)(uint16_t)region);
    return ((RegionFn)RF4(RVA_rf3BackupContinueJustInit))(region);
}

static int s_guestSynced;              /* (defined below with the shared world) */
int mp_local_scene(int talkToo);
static GuestPayload s_lastSelf;
static int s_haveLastSelf;
/* The guest's character is taken only in the field: no fade, no arrival, no scene (talks included). A
 * scene can hold the player in a state the field never has, and a guest stuck in one and leaving
 * (Shift+F10 sends the character up to that moment) gave the host that state to keep; its next save put
 * it in the sidecar and the rejoin came back without the equipped Broadsword and shield (2026-10-29). */
static int self_calm(void)
{
    return !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & (GSF_FADE | GSF_ARRIVING)) && !mp_local_scene(1);
}
static void upload_self(int force)
{
    static uint64_t lastHash;
    MsgPayload m;
    uint64_t h;
    /* only while synced: a guest playing another slot file (the host refused the sync, its character
     * applied by the 300-frame fallback) would otherwise hand the host a character of another world,
     * which the host saves into its slot's sidecar and gives back at the next join */
    if (cfg.mode != MODE_GUEST || !s_peer[0].connected || !s_guestSynced || !s_selfApplied) return;
    if (self_calm()) { if (!capture_self(&m.p)) return; }
    else if (s_haveLastSelf) m.p = s_lastSelf;   /* mid-scene: the last field frame (cache_self) */
    else return;
    h = fnv(0xCBF29CE484222325ull, &m.p, sizeof m.p);
    if (h == lastHash && !force) return;
    lastHash = h;
    m.type = M_PAYLOAD;
    m.guestId = cfg.guest_id;
    send_to(0, 1, &m, sizeof m);
}

static int s_guestSynced;              /* (defined below with the shared world) */
static void upload_and_drain(void);

/* Guest: the character as it was on the last calm frame in the host's world (no fade, no arrival),
 * sent when the world unloads. upload_self runs every 10 s, and by the time the world is gone the
 * player can no longer be captured: what the guest did in its last seconds before the title (an
 * item dropped, a box deposit) stayed in the host's world while its bag came back from the older
 * copy, i.e. duplicated. */
static void cache_self(void)
{
    static GuestPayload g;
    if (cfg.mode != MODE_GUEST || !s_guestSynced || !s_selfApplied) return;
    if (!self_calm()) return;
    if (capture_self(&g)) { s_lastSelf = g; s_haveLastSelf = 1; }
    own_globals((uint8_t *)party()[0]);
}
static void upload_last_self(void)
{
    static MsgPayload m;
    if (!s_haveLastSelf) return;
    s_haveLastSelf = 0;
    if (cfg.mode != MODE_GUEST || !s_netUp || !s_peer[0].connected) return;
    m.type = M_PAYLOAD; m.guestId = cfg.guest_id; m.p = s_lastSelf;
    send_to(0, 1, &m, sizeof m);   /* ahead of M_LOADED(-1): the host still has this guest synced */
    mp_log("world unloading: your character as of its last frame was sent to the host");
}

/* A guest whose save folder is the redirected copy of the host's: nothing it writes there survives
 * the next join, so its save menu writes nothing at all. */
static int guest_plays_host_world(void)
{
    return cfg.mode == MODE_GUEST && s_effStorage[0] && strcmp(s_effStorage, s_realStorage) != 0;
}
int mp_guest_in_host_world(void) { return guest_plays_host_world(); }   /* locks.c: the diary is the host's */

/* The guest's game writes its options (volume, keys, display) into the redirected folder's
 * Settings.plist, which the next join overwrites with the real one. Copy it back to the guest's real
 * save folder whenever it is newer (every 10 s and when the game closes), so options persist. */
static void guest_settings_writeback(void)
{
    char eff[MAX_PATH], real[MAX_PATH];
    WIN32_FILE_ATTRIBUTE_DATA a, b;
    if (!guest_plays_host_world()) return;
    snprintf(eff, sizeof eff, "%s\\Settings.plist", s_effStorage);
    snprintf(real, sizeof real, "%s\\Settings.plist", s_realStorage);
    if (!GetFileAttributesExA(eff, GetFileExInfoStandard, &a)) return;
    if (GetFileAttributesExA(real, GetFileExInfoStandard, &b) && CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) <= 0) return;
    if (CopyFileA(eff, real, FALSE)) mp_log("options: your game settings were saved to your own Settings.plist");
}

/* Guest: the save menu's data save. The character goes to the host (which keeps it in the slot's
 * sidecar at its next save), the host is told, and the player gets a toast. */
static void guest_menu_saved(void)
{
    if (s_netUp && s_peer[0].connected && s_guestSynced && s_selfApplied) {
        uint8_t t = M_SAVED;
        upload_self(1);
        send_to(0, 1, &t, 1);
        hud_toast("Your character was sent to the host: it is saved with the host's next save");
        mp_log("save menu: nothing written here; your character was sent to the host");
    } else {
        hud_toast("Not saved: this is the host's world and the host is not connected");
        mp_log("save menu: nothing written (the host's world, no host to send your character to)");
    }
}

/* rf3BackupSaveInit(task, region): the save menu writing slot region-21.
 * Host: write every guest's latest character into that slot's sidecar.
 * Guest in the host's world: no save task at all (see sys_save_hook). */
typedef void (__fastcall *SaveInitFn)(void *task, uint64_t region);
static void __fastcall save_init_hook(void *task, uint64_t region)
{
    char path[MAX_PATH];
    int n = file_no_for_region((unsigned)(uint16_t)region), i;
    if (guest_plays_host_world()) { if (n >= 0) guest_menu_saved(); return; }
    charmodel_presave();
    npcs_presave();
    ((SaveInitFn)RF4(RVA_rf3BackupSaveInit))(task, region);
    charmodel_postsave();
    if (n < 0) return;
    if (cfg.mode == MODE_GUEST) return;   /* a guest that never joined: its own save, no sidecar */
    if (cfg.mode == MODE_HOST) savenag_saved();   /* netsave: the save reminder counts from today */
    if (cfg.mode == MODE_HOST && (events_busy_mask() & ~1)) {
        /* A guest's character only ever reaches the host from the field (self_calm), so this save holds
         * it as it was before the event; the event's world changes are in as far as they have run. */
        int p;
        for (p = 1; p < 4; p++) if (events_busy_mask() & (1 << p)) break;
        mp_log("saved while player %d is in an event: its character is saved as it was before the event", p + 1);
        { char t[96]; snprintf(t, sizeof t, "Saved while Player %d is in an event: save again once it is over", p + 1); hud_toast(t); }
    }
    s_curSlotFile = n;
    sidecar_path(path, sizeof path, n);
    for (i = 0; i < KNOWN_MAX; i++)
        if (s_known[i].have)
            mp_log("saving guest %016llX into slot file %d: %s", (unsigned long long)s_known[i].id, n,
                   sidecar_store(path, s_known[i].id, (const uint8_t *)&s_known[i].p, sizeof s_known[i].p) ? "ok" : "FAILED");
}

/* The other half of a menu save: rf3BackupSaveInit(task, slot+1) at +0x1580EA runs Save_UserSlot_Init
 * (the slot's row, occupancy bit and current-slot word in the system buffer) and writes rf4_sys.sav.
 * A guest in the host's world skips it too. With no task spawned, g_saveTaskHandle stays NULL, so
 * SaveLoadMenu_TickAwaitSaveComplete goes on at once to its "saved" text. The globals the task would
 * touch end as after a real save: the busy bit (+0xE15990 bit 4, set by the caller) is restored by
 * SaveTask_OnDestroy from the task's copy, i.e. left as it was, and SaveTask_TickOpenAndStartWrite /
 * rf3BackupSaveMainWait save and restore g_saveSlotKind/Index around the write. */
static void __fastcall sys_save_hook(void *task, uint64_t region)
{
    if (guest_plays_host_world()) { mp_log("save menu: rf4_sys.sav not written (the host's world)"); return; }
    ((SaveInitFn)RF4(RVA_rf3BackupSaveInit))(task, region);
}

/* ------------------------------------------------------------------ shared world */

static uint8_t *s_scratch;             /* region-delta / snapshot buffer */
#define SCRATCH_BYTES (1 << 20)
static uint32_t s_night;               /* nights passed this session (tags full snapshots) */
static int      s_bedArmed;            /* daybugs: PF_IN_BED was raised by a bed here ... */
static uint32_t s_bedNight;            /* ... while the host's night count was this */
static int      s_inNight;             /* local night running, or waiting for the host's result */
static int      s_nightDoneLocal;
static int      s_guestSynced;         /* guest: playing the host's world with its snapshot applied */
/* guest: messages held back while the local night runs */
static struct Held { struct Held *next; int len; uint8_t *msg; } *s_held, **s_heldTail = &s_held;
#define HELD_MAX 4   /* secnet: M_FULLs held over a guest's own night (one arrives per morning) */

static int world_ready(void) { return s_worldLoaded && s_arrived; }
static int ss_ready(void *ctx) { (void)ctx; return world_ready(); }
static int s_applyingFull;
/* guest: the resync after a lone night is on its way (sceneresults): its full also replaces this PC's
 * clock, which the night moved to the next morning and a scene may have moved on (SkipToTime) */
static int s_loneResync;
/* host (daybugs): the guests' messages held through the night are being applied (host_morning) */
static int s_applyingHeld;

#define RVA_g_calendarTask 0xE96008   /* CalendarTask_t*: work +0xB0 (the clock region) */
static uint32_t s_clockFenceUntil, s_clockFenceMin;
static int      s_pauseFrom = -1;        /* player whose scene stopped the clock (-1 none); = s_me on that PC */
/* a clock reading (minute, hour, day, season, year) as minutes since year 0 */
static uint32_t clk_minutes(const uint32_t t[5]) { return ((((t[4] * 4u + t[3]) * 30u + t[2]) * 24u + t[1]) * 60u) + t[0]; }

/* The clock region (calendar work +4..+23: minute, hour, day, season, year; the later time wins).
 * A full snapshot copies it as is: the world arrives with it. A delta never jumps the clock across an
 * hour, which would skip the per-hour callbacks (NPC schedules, flag clears, 6:00 day work, 8:00
 * shipping): within the same hour the minutes are copied; for a later hour this PC's clock is set to
 * minute 59, so the game rolls the hour itself and the next delta catches up. */
static int clock_write_hook(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len)
{
    uint32_t *w, want[5];
    (void)ctx;
    if (strcmp(g_state_regions[region].name, "clock") || off + len > sizeof want) return 0;
    if (s_applyingFull) return 0;
    w = (uint32_t *)((uint8_t *)dst - off) - 1;   /* dst is the run's start inside the element; work +0 = seconds */
    memcpy(want, w + 1, sizeof want);
    memcpy((uint8_t *)want + off, src, len);
    /* this PC's story holds the clock for everyone: its time is the time (the others take it from the stop) */
    if (s_pauseFrom >= 0 && s_pauseFrom == s_me) return 1;
    /* a scene just set the time back on every PC: a later clock sent before the others had it is ignored */
    if (s_clockFenceUntil && (int32_t)(s_clockFenceUntil - s_tick) > 0 && clk_minutes(want) > s_clockFenceMin + 15) return 1;
    /* the same day: minutes copied, a later hour rolled by this PC's own clock, the seconds restarted
     * (clock_logic.h; clockpause 2026-10-23: the pure rule moved there for tests/clock_test.c, unchanged).
     * A PC in a menu or a scene follows the others' time this way while its own clock stands. */
    if (clk_merge_same_day(w, want)) return 1;
    {
        /* another day. A guest copies it (its daily work is skipped; the host's world follows).
         * The host runs it through the calendar, so every crossed hour fires its callbacks, 6:00
         * (the day's work) included; world.c then sends the new day to everyone. */
        uint32_t t[6];
        if (cfg.mode != MODE_HOST) return 0;
        if (s_applyingHeld) {
            /* daybugs: a guest's update held through the host's night carries the clock it had then; a later day
             * in it (a night of its own) applied on top of the host's own morning advanced the world twice for
             * one night. The morning's date is the host's. */
            mp_log("clock: a held guest update's day (%u-%u-%u %u:%02u) ignored: the morning is the host's",
                   want[4], want[3], want[2] + 1, want[1], want[0]);
            return 1;
        }
        t[0] = 0; memcpy(t + 1, want, sizeof want);
        ((void (__fastcall *)(uint32_t *))RF4(RVA_Calendar_SetAbsoluteDateTimeAndAdvance))(t);
        mp_log("clock: a guest's later day reached the host (%u-%u-%u %u:%02u)", want[4], want[3], want[2] + 1, want[1], want[0]);
        return 1;
    }
}

/* ------------------------------------------------------------------ scene clock ops, authoritative
 *
 * The clock region's later time wins, so a scene that set the time back (op 467 SetTime / 469
 * SetOrAddCalendarDate to an earlier time) was undone within a game minute by the other PCs' clocks, and
 * op 465 SetCalendarPauseFlag stopped only its own PC's clock, which the others' minutes moved on. Now the
 * PC whose scene ran the op sends the result (events.c wraps the three slots): an earlier time is set on
 * every PC the way the op sets it, and a scene stop holds every PC's clock until the stopping PC's runs
 * again. A later time keeps the region's rule, which rolls every crossed hour with its callbacks. */
#define RVA_Calendar_NormalizeTimeCarry     0x19BF60
#define RVA_Calendar_FastForwardForSleep    0x19BCF0
#define RVA_BottomUI_RefreshClockAndWeather 0x85D80
#define CAL_SET_FLAGS    56   /* u32: |= 4 (and 0x10 around the fast-forward), as the ops do */
#define CAL_SET_MASK     64   /* u32: |= 0xFFFF */
#define CAL_RUN          60   /* u8: 1 = the clock runs (cleared by dialogue lines and op 465) */
#define CAL_SLEEPWORK    48   /* u32: 0 during the ops' fast-forward */
#define CLOCK_FENCE      (5 * 60)        /* frames: the other PCs' later clock still in flight is ignored */
#define CLOCK_PAUSE_MAX  (5 * 60 * 60)   /* frames: a stop whose end never came is let go */
#define RVA_g_currentSceneContext_mp 0xE3CB10
#define CTX_STOP_BIT 0x10000u
enum { CS_TIME = 1, CS_PAUSE = 2,
       CS_STOPBIT = 3 };   /* op 465 ran on the sender: paused = its bit 0 (1 stop, 0 release), for every PC's scene context */
#pragma pack(push, 1)
typedef struct { uint8_t type, from, what, paused; uint32_t t[5]; } MsgClockSet;   /* t = minute, hour, day, season, year */
#pragma pack(pop)
static uint32_t s_pauseAt, s_pauseSentAt, s_pauseRunN;

static uint8_t *cal_work(void)
{
    uint8_t *task = RF4V(uint8_t *, RVA_g_calendarTask);
    return task ? *(uint8_t **)(task + TASK_WORK_BUFFER) : NULL;
}

static void clock_send(const MsgClockSet *m, int except)
{
    int i;
    if (cfg.mode == MODE_GUEST) { if (s_guestSynced) send_to(0, 1, m, sizeof *m); return; }
    for (i = 1; i < MAX_PEERS; i++) if (i != except && s_peer[i].synced) send_to(i, 1, m, sizeof *m);
}

/* set the time on this PC the way ops 467 / 469 do: the fields, the carry, the fast-forward, the clock UI */
static void clock_set_here(const uint32_t t[5])
{
    uint8_t *w = cal_work();
    uint8_t run;
    uint32_t sleep;
    if (!w) return;
    *(uint32_t *)w = 0;
    memcpy(w + 4, t, 20);
    *(uint32_t *)(w + CAL_SET_FLAGS) |= 4;
    *(uint32_t *)(w + CAL_SET_MASK) |= 0xFFFF;
    ((void (__fastcall *)(int *))RF4(RVA_Calendar_NormalizeTimeCarry))((int *)w);
    run = w[CAL_RUN];
    sleep = *(uint32_t *)(w + CAL_SLEEPWORK);
    *(uint32_t *)(w + CAL_SET_FLAGS) |= 0x10;
    w[CAL_RUN] = 1;
    *(uint32_t *)(w + CAL_SLEEPWORK) = 0;
    ((void (__fastcall *)(void *))RF4(RVA_Calendar_FastForwardForSleep))(w);
    *(uint32_t *)(w + CAL_SLEEPWORK) = sleep;
    w[CAL_RUN] = run != 0;
    ((void (__fastcall *)(void))RF4(RVA_BottomUI_RefreshClockAndWeather))();
    s_clockFenceUntil = s_tick + CLOCK_FENCE;
    s_clockFenceMin = clk_minutes(t);
}

/* events.c, after op 465 / 467 / 469 ran on this PC: before / after = calendar work +4..+23 */
void mp_scene_clock(int op, const uint32_t before[5], const uint32_t after[5], int pausedNow)
{
    MsgClockSet m;
    if (!world_ready() || !mp_others_present() || (cfg.mode == MODE_GUEST && !s_guestSynced)) return;
    memset(&m, 0, sizeof m);
    m.type = M_CLOCKSET;
    m.from = (uint8_t)s_me;
    if (op == 465) {
        /* The scene context's stop bit (+0x74 0x10000) is each PC's own, and story scenes run on one PC only: the
         * prologue's stop (bank 211) ran on the host and its release (bank 211 type 15 pc 0x3260, op 465 at 0x32C2)
         * on another PC, so the host's bit stayed set and it held everyone's clock at 8:00 for good (2026-10-30).
         * Both go to every PC now; the holder lets go once its clock runs again. */
        MsgClockSet b;
        if (pausedNow < 0) return;
        memset(&b, 0, sizeof b);
        b.type = M_CLOCKSET; b.from = (uint8_t)s_me; b.what = CS_STOPBIT; b.paused = (uint8_t)pausedNow;
        clock_send(&b, -1);
        mp_log("clock: op 465 (%s) ran here; sent to everyone", pausedNow ? "stop" : "release");
        if (!pausedNow || s_pauseFrom == s_me) return;
        m.what = CS_PAUSE; m.paused = 1;
        memcpy(m.t, after, sizeof m.t);   /* the held time: the others take it */
        s_pauseFrom = s_me; s_pauseAt = s_tick; s_pauseRunN = 0; s_pauseSentAt = s_tick;
        mp_log("clock: this PC's scene stopped the clock (op 465); stopped for everyone until it runs here again");
        clock_send(&m, -1);
        return;
    }
    if (clk_minutes(after) >= clk_minutes(before)) return;   /* later: the region's rule carries it with every hour's callbacks */
    m.what = CS_TIME;
    memcpy(m.t, after, sizeof m.t);
    s_clockFenceUntil = s_tick + CLOCK_FENCE;
    s_clockFenceMin = clk_minutes(after);
    mp_log("clock: this PC's scene set the time back to %u-%u-%u %u:%02u (op %d); set for everyone",
           after[4], after[3], after[2] + 1, after[1], after[0], op);
    clock_send(&m, -1);
}

static void on_clockset(int peer, const MsgClockSet *m)
{
    int from = cfg.mode == MODE_HOST ? peer : m->from;
    if (!world_ready() || from == s_me || from < 0 || from >= MAX_PEERS) return;
    if (m->what == CS_TIME) {
        if (m->t[0] > 59 || m->t[1] > 23 || m->t[2] > 29 || m->t[3] > 3) return;
        clock_set_here(m->t);
        mp_log("clock: player %d's scene set the time to %u-%u-%u %u:%02u", from + 1, m->t[4], m->t[3], m->t[2] + 1, m->t[1], m->t[0]);
    } else if (m->what == CS_PAUSE) {
        if (m->paused) {
            uint8_t *w = cal_work();
            if (s_pauseFrom != from) mp_log("clock: player %d's story holds the clock at %u:%02u; held here too", from + 1, m->t[1], m->t[0]);
            s_pauseFrom = from; s_pauseAt = s_tick;
            /* the held time is the stopping PC's (later or earlier): set here as the ops set it */
            if (w && m->t[0] <= 59 && m->t[1] <= 23 && m->t[2] <= 29 && m->t[3] <= 3 && (m->t[1] || m->t[0] || m->t[4])
                && clk_minutes((const uint32_t *)(w + 4)) != clk_minutes(m->t)) clock_set_here(m->t);
        } else if (s_pauseFrom == from) {
            uint8_t *w = cal_work();
            s_pauseFrom = -1;
            if (w && !mp_local_scene(1)) w[CAL_RUN] = 1;   /* a scene running here sets it at its end */
            mp_log("clock: player %d's clock runs again; so does this one", from + 1);
        }
    } else if (m->what == CS_STOPBIT) {
        uint32_t *ctx74 = (uint32_t *)((uint8_t *)RF4(RVA_g_currentSceneContext_mp) + 0x74);
        uint8_t *w = cal_work();
        if (m->paused) *ctx74 |= CTX_STOP_BIT;
        else {
            *ctx74 &= ~CTX_STOP_BIT;
            if (w && s_pauseFrom == s_me && !mp_local_scene(1)) w[CAL_RUN] = 1;   /* this PC held it: it runs again */
        }
        mp_log("clock: player %d's op 465 (%s) applied here", from + 1, m->paused ? "stop" : "release");
    } else return;
    if (cfg.mode == MODE_HOST) { MsgClockSet r = *m; r.from = (uint8_t)from; clock_send(&r, peer); }
}

static void clock_pause_end(const char *why)
{
    MsgClockSet m;
    uint8_t *w = cal_work();
    int from = s_pauseFrom;
    if (from < 0) return;
    s_pauseFrom = -1;
    if (w && !mp_local_scene(1)) w[CAL_RUN] = 1;
    mp_log("clock: the shared clock stop ends (%s)", why);
    if (cfg.mode == MODE_HOST || from == s_me) {
        memset(&m, 0, sizeof m);
        m.type = M_CLOCKSET; m.from = (uint8_t)from; m.what = CS_PAUSE; m.paused = 0;
        clock_send(&m, -1);
    }
}

/* every frame: the stopping PC watches its own clock; the others keep theirs stopped */
/* This PC's story holds its clock: the scene context's op-465 bit (+0x74 0x10000: NpcAi_FinalizeEventAndPostTick
 * +0x1F663A does not set the run byte again at a scene's end) with the run byte clear, outside a scene. Taken
 * from the state, not only from the op: a stop made before the session or before a guest joined was never
 * sent, the other clock ran on, and the region's rule put this PC at minute 59 every frame, an hour roll its
 * stopped clock never made: frozen at 8:59 while the guest's time ran (2026-10-30). */
static uint32_t s_stopSeenN;
static int my_story_stop(void)
{
    uint8_t *w = cal_work();
    uint32_t ctx74 = *(uint32_t *)((uint8_t *)RF4(RVA_g_currentSceneContext_mp) + 0x74);
    return w && (ctx74 & CTX_STOP_BIT) && !w[CAL_RUN] && !mp_local_scene(1);
}
static void clock_stop_send(int paused)
{
    MsgClockSet m;
    uint8_t *w = cal_work();
    memset(&m, 0, sizeof m);
    m.type = M_CLOCKSET; m.from = (uint8_t)s_me; m.what = CS_PAUSE; m.paused = (uint8_t)paused;
    if (w) memcpy(m.t, w + 4, sizeof m.t);   /* the held time: the others take it */
    clock_send(&m, -1);
    s_pauseSentAt = s_tick;
}

static void clock_pause_tick(void)
{
    uint8_t *w = cal_work();
    if (!world_ready() || !w || !mp_others_present()) { s_pauseFrom = -1; s_stopSeenN = 0; return; }
    if (s_pauseFrom < 0) {
        if (!my_story_stop()) { s_stopSeenN = 0; return; }
        if (++s_stopSeenN < 30) return;
        s_pauseFrom = s_me; s_pauseAt = s_tick; s_pauseRunN = 0;
        mp_log("clock: this PC's story holds its clock (op 465) at %u:%02u; held for everyone until it runs again",
               *(uint32_t *)(w + 8), *(uint32_t *)(w + 4));
        clock_stop_send(1);
        return;
    }
    if (s_pauseFrom == s_me) {
        /* dialogue lines clear the run byte and a scene's end sets it: 30 frames running = the stop is over */
        if (w[CAL_RUN]) { if (++s_pauseRunN >= 30) { s_stopSeenN = 0; clock_pause_end("its clock runs again"); return; } }
        else s_pauseRunN = 0;
        if (s_tick - s_pauseSentAt >= 300) clock_stop_send(1);   /* a player joining meanwhile hears it too */
        return;
    }
    if (s_tick - s_pauseAt > CLOCK_PAUSE_MAX) { clock_pause_end("no end came for 5 minutes"); return; }
    w[CAL_RUN] = 0;
}

static int write_hook(void *ctx, int region, uint32_t off, void *dst, const void *src, uint32_t len)
{
    return clock_write_hook(ctx, region, off, dst, src, len) || world_write_hook(ctx, region, off, dst, src, len);
}

/* ShippingBin_ProcessOvernight (+0x5F000) turns the bin into gold, points and records; its callers
 * add the returned gold. The bin and gold are shared, so only the host runs it: on a guest in a
 * session the call returns 0 and leaves the bin alone (the host empties it and the change syncs). */
typedef uint64_t (__fastcall *ShipFn)(void *page);
static void *s_shipPending;   /* guest, own bin: shipped once the host's morning has arrived */

/* 8:00 during play (Calendar_TimeAdvance): with its own bin a guest ships it like solo play; the
 * gold and records it changes reach the host as ordinary deltas. */
static uint64_t __fastcall shipping_hook(void *page)
{
    if (cfg.mode == MODE_GUEST && s_guestSynced && options_get(OPT_SHARED_BIN)) { mp_log("shipping: left to the host"); return 0; }
    return ((ShipFn)RF4(RVA_ShippingBin_ProcessOvernight))(page);
}

/* The night (Player_SleepInBed): the host's morning snapshot would overwrite whatever a guest's own
 * shipping adds now, so a guest with its own bin ships it after that snapshot (ship_pending_bin). */
static uint64_t __fastcall shipping_sleep_hook(void *page)
{
    if (cfg.mode == MODE_GUEST && s_guestSynced) {
        if (options_get(OPT_SHARED_BIN)) { mp_log("shipping: left to the host"); return 0; }
        s_shipPending = page;
        mp_log("shipping: your own bin ships when the host's morning arrives");
        return 0;
    }
    return ((ShipFn)RF4(RVA_ShippingBin_ProcessOvernight))(page);
}

static void ship_pending_bin(void)
{
    uint32_t *gold = (uint32_t *)RF4(RVA_g_goldAndMaterials);
    uint64_t got;
    void *page = s_shipPending;
    s_shipPending = NULL;
    if (!page || !world_ready()) return;
    got = ((ShipFn)RF4(RVA_ShippingBin_ProcessOvernight))(page);
    *gold = (uint32_t)(*gold + got > 2000000000ull ? 2000000000ull : *gold + got);   /* the loader's cap */
    mp_log("shipping: your bin earned %llu G", (unsigned long long)got);
    if (got) hud_toastf("Shipping: %llu G", (unsigned long long)got);
}

static void send_full(int peer)
{
    MsgFull *m = (MsgFull *)s_scratch;
    GuestPayload *p = known_payload(s_peer[peer].guestId, 0);
    int n;
    if (p) {   /* a newer character than the guest's sidecar file: sent first, applied before the snapshot */
        MsgPayload mp;
        mp.type = M_PAYLOAD; mp.guestId = s_peer[peer].guestId; mp.p = *p;
        send_to(peer, 1, &mp, sizeof mp);
    }
    m->type = M_FULL;
    m->hasPayload = p != NULL;
    m->night = s_night;
    n = ss_full_snapshot_for_peer(peer - 1, s_scratch + sizeof *m, SCRATCH_BYTES - (int)sizeof *m);
    if (n < 0) { mp_log("full snapshot needs %d bytes; not sent", -n); return; }
    send_to(peer, 1, s_scratch, (int)sizeof *m + n);
    s_peer[peer].synced = 1;
    mp_log("player %d synced: full snapshot %d bytes (night %u)", peer + 1, n, s_night);
}

/* Guest, still in the host's world: ask for the full snapshot again (M_LOADED + ML_RESYNC) */
static void send_resync(void)
{
    uint8_t m[sizeof(MsgLoaded) + 1];
    MsgLoaded *l = (MsgLoaded *)m;
    l->type = M_LOADED;
    l->slotFile = (int16_t)s_curSlotFile;
    m[sizeof(MsgLoaded)] = ML_RESYNC;
    send_to(0, 1, m, sizeof m);
}

/* Host: a guest plays the host's world only when it loaded the same slot file. */
static void host_check_sync(int peer)
{
    Peer *p = &s_peer[peer];
    if (!p->connected || p->synced) return;
    if (p->slotFile < 0 || !world_ready() || s_inNight) return;
    if (p->slotFile != s_curSlotFile) {
        static const char txt[] = "\x07" "The host is playing another save file.";
        send_to(peer, 1, txt, sizeof txt);
        PEER_LOG(peer, "player %d loaded slot file %d, the host plays %d: not synced", peer + 1, p->slotFile, s_curSlotFile);   /* secrelay: one per M_LOADED */
        p->slotFile = -1;   /* until it loads again */
        return;
    }
    if (!rb_take1(&s_fullBudget[peer], GetTickCount(), 1000000u / FULL_EVERY_MS, FULL_BURST)) {   /* secrelay */
        if (!s_fullWaiting[peer]) mp_log("player %d asks for the whole world again too often; its snapshot waits (%d at once, then one every %d s)",
                                         peer + 1, FULL_BURST, FULL_EVERY_MS / 1000);
        s_fullWaiting[peer] = 1;
        return;
    }
    s_fullWaiting[peer] = 0;
    send_full(peer);
}

static void guest_apply_self_now(void)
{
    if (s_selfApplied || !world_ready()) return;
    apply_self(s_haveHostPayload ? &s_hostPayload : s_haveFilePayload ? &s_filePayload : NULL);
    s_selfApplied = 1;
    mp_log("your character is in place (%s)", s_haveHostPayload ? "host's copy" : s_haveFilePayload ? "sidecar" : "new");
}

/* ------------------------------------------------------------------ quick join (quickjoin.c)
 *
 * The host tells its guests where it is (M_HOSTSTATE: in its world or not, which slot file, that
 * file's stamp), on connect and whenever it changes; a save changes the stamp. A guest whose copy of
 * that file is missing or older asks for the folder again (M_SAVESREQ -> M_SAVES) and rewrites its
 * redirected folder, but only at the title, never while a world is loaded. With a current copy,
 * Story Mode on the guest's title loads the host's slot directly (quickjoin.c). */

static MsgHostState s_hostSent;        /* host: the state last sent */
static MsgHostState s_hostState;       /* guest: the host's state */
static int      s_haveHostState;
static int      s_savesAsked;          /* guest: M_SAVESREQ out, no M_SAVES yet */
static DWORD    s_savesAskedAt;
static uint8_t *s_pendingPack;         /* guest: an M_SAVES that came while a world was loaded */
static int      s_pendingPackLen;
static int      s_rejoinCheck;         /* guest joined again: checks still running (defined with rejoin_start below) */

static void host_state_build(MsgHostState *m)
{
    int slot = world_ready() && s_curSlotFile >= 1 && s_curSlotFile <= 40 ? s_curSlotFile : -1;
    memset(m, 0, sizeof *m);
    m->type = M_HOSTSTATE;
    m->in_world = (uint8_t)(world_ready() != 0);
    m->slot_file = (int16_t)slot;
    m->bank = (uint8_t)(slot > 20);
    if (slot > 0) {
        uint32_t size;
        uint64_t mt;
        if (savepack_stamp(s_effStorage, slot, &size, &mt)) { m->file_size = size; m->file_mtime = mt; }
    }
}

/* Host, every 30 frames: send the state when it changed (a save shows as a new stamp once written). */
static void host_state_tick(int force)
{
    MsgHostState m;
    int i;
    if (cfg.mode != MODE_HOST || !s_netUp) return;
    if (!force && s_tick % 30) return;
    host_state_build(&m);
    if (!force && !memcmp(&m, &s_hostSent, sizeof m)) return;
    s_hostSent = m;
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected) send_to(i, 1, &m, sizeof m);
    mp_log("host state: %s, slot file %d (%u bytes, stamp %016llX)", m.in_world ? "in the world" : "not in a world",
           m.slot_file, m.file_size, (unsigned long long)m.file_mtime);
}

/* Guest: is our copy of the host's slot file the one the host has? */
static int guest_copy_current(void)
{
    uint32_t size;
    uint64_t mt;
    if (!s_haveHostState || s_hostState.slot_file < 1 || !s_hostState.file_size) return 0;
    return savepack_stamp(s_effStorage, s_hostState.slot_file, &size, &mt)
        && size == s_hostState.file_size && mt == s_hostState.file_mtime;
}

static int guest_in_session(void) { return cfg.mode == MODE_GUEST && s_netUp && s_peer[0].connected; }

void mp_quickjoin_fetch(void)
{
    uint8_t t = M_SAVESREQ;
    if (!guest_in_session() || !guest_plays_host_world() || s_worldLoaded || s_pendingPack) return;
    if (s_savesAsked && GetTickCount() - s_savesAskedAt < 30000) return;
    s_savesAsked = 1;
    s_savesAskedAt = GetTickCount();
    send_to(0, 1, &t, 1);
    mp_log("quick join: my copy of slot file %d is not the host's; asking for its save folder", s_hostState.slot_file);
}

/* Guest: write a received save folder (at the title only), then re-read rf4_sys.sav, which the game
 * read at boot (the title's slot rows and the bank's current-slot words come from it). */
static void guest_apply_pack(void)
{
    /* joining from the title after a failed boot join: kept until the save folder is the guest copy */
    if (!s_pendingPack || s_worldLoaded || !quickjoin_at_title() || !guest_plays_host_world()) return;
    if (unpack_saves(s_effStorage, s_pendingPack, s_pendingPackLen)) {
        quickjoin_reload_system();
        mp_log("quick join: save folder refreshed (slot file %d %s)", s_hostState.slot_file, guest_copy_current() ? "current" : "still older");
    } else mp_log("quick join: the host's save folder could not be written");
    free(s_pendingPack);
    s_pendingPack = NULL;
    s_savesAsked = 0;
}

/* Guest at the title: what the F9 line says, also as a toast when it changes to "the host's new game is not
 * saved yet" or "ready to join" (a host starting a new game, then saving it for the first time). */
static void guest_quickjoin_notice(void)
{
    static int last = -1;
    int st = mp_quickjoin_state(NULL);
    const char *host = hud_player_name(0);
    char t[128];
    if (s_worldLoaded || st == QJ_OFF) { last = -1; return; }
    if (st == last) return;
    if (!host[0]) host = "The host";
    if (st == QJ_HOST_UNSAVED) {
        snprintf(t, sizeof t, "%s started a new game: you can join after its first save.", host);
        hud_toast(t);
        mp_log("quick join: the host plays a new game that is not saved yet");
    } else if (st == QJ_READY && last >= 0) {
        snprintf(t, sizeof t, "%s's world is ready: press Story Mode to join.", host);
        hud_toast(t);
        mp_log("quick join: the host's world can be joined");
    }
    last = st;
}

static void guest_quickjoin_tick(void)
{
    if (cfg.mode != MODE_GUEST) return;
    guest_apply_pack();
    if (s_haveHostState && s_hostState.in_world && s_hostState.slot_file > 0 && !guest_copy_current()) mp_quickjoin_fetch();
    quickjoin_tick();   /* a Story Mode press that waits for the host joins once it is ready */
    guest_quickjoin_notice();
}

int mp_quickjoin_state(int *slotFile)
{
    if (cfg.mode != MODE_GUEST) return QJ_OFF;
    /* joined from the title: the scripts and files are being checked (rejoin_on_message); after a failed
     * boot join the save folder is still this PC's own until then */
    if (s_rejoinCheck && s_netUp && s_peer[0].connected) { if (slotFile) *slotFile = -1; return QJ_FETCHING; }
    if (!guest_plays_host_world()) return QJ_OFF;
    if (!s_netUp || !s_peer[0].connected) return QJ_NOT_CONNECTED;
    if (slotFile) *slotFile = s_haveHostState ? s_hostState.slot_file : -1;
    if (!s_haveHostState || !s_hostState.in_world) return QJ_HOST_AT_TITLE;
    if (s_hostState.slot_file < 1) return QJ_HOST_UNSAVED;
    if (s_pendingPack || !guest_copy_current()) return QJ_FETCHING;
    return QJ_READY;
}

static uint64_t __fastcall load_just_init_hook(uint64_t region);
uint64_t mp_quickjoin_load(unsigned region) { return load_just_init_hook(region); }

/* F9 panel, guest at the title */
int mp_quickjoin_line(char *buf, int n)
{
    int slot = -1, st = mp_quickjoin_state(&slot);
    const char *host = hud_player_name(0);
    if (st == QJ_OFF || s_worldLoaded) return 0;
    if (!host[0]) host = "the host";
    switch (st) {
    case QJ_READY:
        if (slot > 20) snprintf(buf, n, "Story Mode joins %s's world (Newlywed slot %d)", host, slot - 20);
        else snprintf(buf, n, "Story Mode joins %s's world (slot %d)", host, slot);
        break;
    case QJ_NOT_CONNECTED: snprintf(buf, n, "Story Mode: not connected to the host"); break;
    case QJ_HOST_AT_TITLE: snprintf(buf, n, "Story Mode: %s is not in a world yet", host); break;
    case QJ_HOST_UNSAVED:  snprintf(buf, n, "Story Mode: %s has not saved its new game yet", host); break;
    default:               snprintf(buf, n, "Story Mode: getting %s's save...", host); break;
    }
    return 1;
}

/* ------------------------------------------------------------------ joining from the title
 *
 * A guest that left (Shift+F10, or its host left and it went back to the title) joins again with
 * Shift+F10 at the title, without restarting the game: the host and port are read again from
 * rf4mp.ini (so another host can be joined), the connect runs on its own thread (the title keeps
 * running), and the host then sends what it sends every new guest (M_OPTIONS, M_SHARELIST, M_SAVES,
 * M_HOSTSTATE): the save folder is written at the title as for a quick-join refresh, and Story Mode
 * joins. What the game loaded at boot is checked first: the scripts (resident since boot, scriptsync.c)
 * are swapped for the host's at the title when they differ, and the shared files (the game's file
 * index, sharedfiles.c) must be the ones this game started with; otherwise the guest leaves again and
 * says to restart.
 *
 * A guest whose join at boot failed (s_lateJoin: the host was not up yet, a wrong address, a timeout)
 * plays its own saves with the mode off and joins the same way from the title (Shift+F10, the F9 panel's
 * Join, or an automatic try every [mp] join_retry seconds until it loads a game of its own; late_frame).
 * The connect switches the mode to guest; its save folder stays its own until every check has passed
 * (RJ_LATE: the host's saves wait in memory, Story Mode waits), then latejoin_switch_storage points the
 * game at the guest copy. Its shared files must be none, or the same as its own (the index holds no
 * file of the host's); otherwise they are downloaded for the next start and it leaves, saying why. */
#define RJ_SCRIPTS 1    /* M_FILE answers awaited */
#define RJ_FILES   2    /* M_SHARELIST awaited */
#define RJ_SAVES   4    /* late join: M_SAVES awaited */
#define RJ_FILESDL 8    /* late join: the host's shared files are downloading for the next start */
#define RJ_LATE    16   /* late join: the save folder is still this PC's own */
#define RJ_WAIT    (RJ_SCRIPTS | RJ_FILES | RJ_SAVES | RJ_FILESDL)
static volatile LONG s_rejoinState;    /* 0 idle, 1 connecting (thread), 2 the connect returned */
static HANDLE   s_rejoinThread;
static int      s_rejoinRes;
static int      s_rejoinSec;           /* netcrypt: the NET_SEC_* that stopped the last connect (0 none) */
static JoinBlob s_rejoinBlob;
static JoinReply s_rejoinReply;
static int      s_rejoinCheck;         /* RJ_*: answers still awaited after the connect (tentative definition above) */
static uint32_t s_rejoinAt;
static int      s_rejoinQuiet;         /* an automatic try: a failed connect is not toasted */
static char     s_rjRestart[192];      /* late join: why a restart is needed, said once the downloads are done */

static DWORD WINAPI rejoin_thread(LPVOID arg)
{
    int rl = sizeof s_rejoinReply;
    (void)arg;
    memset(&s_rejoinReply, 0, sizeof s_rejoinReply);
    s_rejoinRes = net_connect(cfg.host, (uint16_t)cfg.port, &s_rejoinBlob, sizeof s_rejoinBlob, 30000, &s_rejoinReply, &rl);
    s_rejoinSec = s_rejoinRes == NET_SECURITY ? net_security(NULL, 0, NULL, 0) : 0;   /* netcrypt: a refusal (rejoin_tick) */
    if (s_rejoinRes == NET_SECURITY) s_rejoinRes = security_refusal(&s_rejoinReply);
    if (s_rejoinRes == NET_OK) joinauth_guest_connected(&s_rejoinReply, rl, s_rejoinBlob.guestId);   /* joinapprove */
    older_host_why(&s_rejoinReply, s_rejoinRes);
    InterlockedExchange(&s_rejoinState, 2);
    return 0;
}

static int rejoin_possible(void)
{
    return cfg.mode == MODE_GUEST && !s_netUp && !s_rejoinState && guest_plays_host_world() && !s_worldLoaded && !s_toTitle;
}

/* a guest whose boot join failed, at the title with nothing loaded */
static int latejoin_possible(void)
{
    return s_lateJoin && cfg.mode == MODE_OFF && !s_netUp && !s_rejoinState && !s_worldLoaded && quickjoin_at_title();
}

static void rejoin_start(int quiet)
{
    char ini[MAX_PATH], host[sizeof cfg.host];
    snprintf(ini, sizeof ini, "%s\\rf4mp.ini", s_dir);   /* the host may have changed since boot */
    cfg_str("host", "127.0.0.1", host, sizeof host, ini);
    snprintf(cfg.host, sizeof cfg.host, "%s", host);
    cfg.port = cfg_int("port", 47774, ini);
    net_shutdown();   /* a host that left leaves the context running with no peer; net_connect needs it stopped */
    build_join_blob(&s_rejoinBlob);
    s_joinFailed[0] = 0;
    s_rejoinQuiet = quiet;
    s_lateTry = s_tick;
    s_rejoinState = 1;
    if (!(s_rejoinThread = CreateThread(NULL, 0, rejoin_thread, NULL, 0, NULL))) { s_rejoinState = 0; hud_toast("Could not start joining"); return; }
    mp_log("%s: connecting to %s:%d%s", s_lateJoin ? "joining from the title" : "joining again", cfg.host, cfg.port, quiet ? " (automatic try)" : "");
    if (!quiet) hud_toastf("Joining %s:%d ...", cfg.host, cfg.port);
}

/* Leave a session that was just joined from the title and cannot be played (at the title: nothing to
 * unload). A late join goes back to the mode off: this PC plays its own saves, as before the try. */
static void rejoin_refuse(const char *why)
{
    int j, late = (s_rejoinCheck & RJ_LATE) != 0;
    mp_log("joining from the title: %s; left the session", why);
    net_shutdown();
    s_netUp = 0;
    memset(s_peer, 0, sizeof s_peer);
    s_rejoinCheck = 0;
    s_haveHostState = 0;
    free(s_pendingPack); s_pendingPack = NULL;
    s_savesAsked = 0;
    scriptsync_rejoin_discard();
    quickjoin_cancel();   /* a Story Mode press waiting for the join */
    for (j = 0; j < MAX_PEERS; j++) hud_player_left(j);
    if (late) {
        sharedfiles_guest_abort();   /* none of the host's files go into the index */
        s_guestSynced = 0;
        cfg.mode = MODE_OFF;
        mp_log("joining from the title: this PC plays its own saves again");
    }
    snprintf(s_joinFailed, sizeof s_joinFailed, "%s", why);
    hud_toastf("Could not join: %s", why);
}

/* The save folder of a guest whose boot join failed becomes <game>\rf4mp\<guest>\Rune Factory 4 Special,
 * at the title, as the boot redirect would have made it (storage_settle). The game asks
 * MageEngine_GetStoragePath (+0x254D90) for the folder every time, and it answers from the engine's cache
 * (+0x1F8): data:/ paths are joined onto it (MageEngine_OpenLocalizedResource +0x3C0EA0), and the file
 * manager finds the save file system as the mount whose root equals it (MFFileManager vslots 61 / 62 / 63 /
 * 64 / 69, +0x2563B0 / +0x2580F0 / +0x257A20 / +0x256FB0 / +0x255A30: the storage mount reference count, vslot 544 = equals). That mount was
 * made for the old folder by BundleManager_LoadManifest (+0x3E5D10): FileSystem_GetOrCreateForRoot
 * (+0x261780) on the storage path, byte +0x71 = 1, BundleManager_Mount(manager, fs, 0x7FFFFFFF)
 * (+0x256E60, under the manager's mutex; LoadVoiceBundle mounts during play the same way). The same is
 * done here for the new folder, then the cache is pointed at it (MFString_assign, in the game's spelling
 * with '/' as at boot). The old mount stays: nothing joins a path onto the old folder any more. The title's
 * slot rows come from rf4_sys.sav, re-read once the host's files are written (guest_apply_pack). */
#define RVA_MageEngine_GetSingleton       0x254930   /* -> the engine (MFPlatform) */
#define RVA_FileSystem_GetOrCreateForRoot 0x261780   /* (MFString *root) -> MFFileSystemExtension_Windows */
#define RVA_BundleManager_Mount           0x256E60   /* (MFFileManager *, fs, priority) */
#define RVA_MFFileManager_Get             0x256180
#define FS_STORAGE_FLAG                   0x71       /* set on the storage mounts by BundleManager_LoadManifest (+0x3E5E27) */
typedef void    *(__fastcall *EnginePtrFn)(void);
typedef uint8_t *(__fastcall *FsForRootFn)(void *root);
typedef uint32_t (__fastcall *MountFn)(void *mgr, void *fs, uint32_t priority);
static int latejoin_switch_storage(void)
{
    char base[MAX_PATH], folder[MAX_PATH], game[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    size_t n;
    int ok = 0;
    snprintf(base, sizeof base, "%s\\rf4mp", s_dir);
    CreateDirectoryA(base, NULL);
    snprintf(base, sizeof base, "%s\\rf4mp\\%s", s_dir, s_guestSub);
    CreateDirectoryA(base, NULL);
    snprintf(folder, sizeof folder, "%s\\%s", base, STORAGE_PRODUCT);
    CreateDirectoryA(folder, NULL);
    if (!s_realStorage[0] || !_stricmp(folder, s_realStorage)) return 0;   /* never this PC's own folder */
    snprintf(src, sizeof src, "%s\\Settings.plist", s_realStorage);   /* the guest's own display / key settings */
    snprintf(dst, sizeof dst, "%s\\Settings.plist", folder);
    CopyFileA(src, dst, FALSE);
    snprintf(game, sizeof game, "%s/%s", base, STORAGE_PRODUCT);
    for (n = 0; game[n]; n++) if (game[n] == '\\') game[n] = '/';
    __try {
        __declspec(align(16)) uint8_t str[64];
        uint8_t *engine = (uint8_t *)((EnginePtrFn)RF4(RVA_MageEngine_GetSingleton))(), *fs;
        void *mgr = ((EnginePtrFn)RF4(RVA_MFFileManager_Get))();
        if (engine && mgr) {
            ((MFStrFn)RF4(RVA_MFString_ctor_))(str, game);
            if ((fs = ((FsForRootFn)RF4(RVA_FileSystem_GetOrCreateForRoot))(str)) != NULL) {
                fs[FS_STORAGE_FLAG] = 1;
                ((MountFn)RF4(RVA_BundleManager_Mount))(mgr, fs, 0x7FFFFFFFu);
                ((MFStrFn)RF4(RVA_MFString_assign))(engine + ENGINE_STORAGE_PATH, str);
                ok = 1;
            }
            ((MFStrFn)RF4(RVA_MFString_dtor_))(str, NULL);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = 0; }
    if (!ok) { mp_log("joining from the title: the save folder could not be switched (the game uses %s)", s_realStorage); return 0; }
    strcpy(s_effStorage, folder);
    mp_log("joining from the title: save folder for the game: %s", game);
    return 1;
}

/* Every check passed: scripts swapped in, the save folder switched (late join), Story Mode joins. The
 * swap is checked before the folder is switched, so a refusal leaves both as they were. */
static void rejoin_progress(void)
{
    char why[96], w[200];
    int late = (s_rejoinCheck & RJ_LATE) != 0, swapped = scriptsync_rejoin_staged();
    if (!s_rejoinCheck || (s_rejoinCheck & RJ_WAIT)) return;
    if (!scriptsync_rejoin_swap(why, sizeof why, 1)) {
        snprintf(w, sizeof w, "the host plays other scripts and %s - go to the title, or restart the game, to join", why);
        rejoin_refuse(w);
        return;
    }
    if (late && !latejoin_switch_storage()) { rejoin_refuse("the save folder could not be switched to the host's - restart the game to join"); return; }
    if (!scriptsync_rejoin_swap(why, sizeof why, 0)) mp_log("joining from the title: %s; this PC's scripts stay", why);   /* cannot happen after the check */
    s_rejoinCheck = 0;
    if (late) s_lateJoin = 0;   /* a guest of the host's world from now on, as one that joined at boot */
    mp_log("joining from the title: %s", swapped ? "the host's scripts are swapped in; its shared files are this game's" : "the host's scripts and shared files are this game's");
    hud_toast(late ? "Joined - Story Mode enters the host's world" : "Joined again - Story Mode enters the host's world");
    guest_apply_pack();   /* the host's saves, kept while the folder was this PC's own */
}

/* Game thread, every frame: take the connect's result; give up on answers that never come. */
static void rejoin_tick(void)
{
    int late;
    if (s_rejoinCheck && s_tick - s_rejoinAt > 3 * 60 * 60) rejoin_refuse((s_rejoinCheck & RJ_FILESDL) ? s_rjRestart : "the host did not answer the file check");
    if ((s_rejoinCheck & RJ_LATE) && s_worldLoaded) rejoin_refuse("a game was loaded while joining - go back to the title to join");
    if (s_rejoinState != 2) return;
    WaitForSingleObject(s_rejoinThread, INFINITE);
    CloseHandle(s_rejoinThread);
    s_rejoinThread = NULL;
    s_rejoinState = 0;
    if (s_rejoinRes != NET_OK) {
        if (s_rejoinSec == NET_SEC_KEY_CHANGED && ask_new_host_key()) {   /* netcrypt: the warning, at the title */
            s_rejoinSec = 0;
            rejoin_start(0);
            return;
        }
        s_rejoinReply.why[63] = 0;
        snprintf(s_joinFailed, sizeof s_joinFailed, "%s", s_rejoinRes == NET_REJECTED ? (s_rejoinReply.why[0] ? s_rejoinReply.why : "the host refused")
                 : s_rejoinRes == NET_FULL ? "the session is full" : "the host did not answer");
        mp_log("joining from the title: %s", s_joinFailed);
        if (!s_rejoinQuiet || s_rejoinRes == NET_REJECTED) hud_toastf("Could not join: %s", s_joinFailed);
        if (s_rejoinRes == NET_REJECTED) s_lateRefused = 1;
        else if (!s_rejoinQuiet) s_lateRefused = 0;   /* a try by hand that got no answer: automatic tries again */
        return;
    }
    late = s_lateJoin && cfg.mode == MODE_OFF;
    if (late && (s_worldLoaded || !quickjoin_at_title())) {   /* a game of its own was loaded meanwhile */
        net_shutdown();
        snprintf(s_joinFailed, sizeof s_joinFailed, "a game was loaded while connecting - join from the title");
        mp_log("joining from the title: %s", s_joinFailed);
        return;
    }
    if (late) cfg.mode = MODE_GUEST;   /* the session runs from here; the save folder stays this PC's until the checks pass */
    if (s_rejoinReply.you < 1 || s_rejoinReply.you >= MAX_PEERS) { s_rejoinCheck = late ? RJ_LATE : 0; rejoin_refuse("the host's reply was not understood"); return; }
    if (s_rejoinReply.build != version_id()) {
        char w[160];
        version_warning(w, sizeof w, s_rejoinReply.build, s_rejoinReply.label, "you", version_id(), version_label());
        mp_log("%s", w);
        hud_toast(w);
    }
    memset(s_peer, 0, sizeof s_peer);
    s_me = s_rejoinReply.you;
    s_peer[0].connected = 1;
    s_netUp = 1;
    s_hostLeft = 0;
    s_haveHostState = 0;
    s_savesAsked = 0;
    s_guestSynced = 0;
    free(s_pendingPack); s_pendingPack = NULL;
    s_rejoinAt = s_tick;
    s_rejoinCheck = RJ_FILES | (late ? RJ_LATE | RJ_SAVES : 0);
    if (scriptsync_rejoin_check()) s_rejoinCheck |= RJ_SCRIPTS;
    mp_log("joining from the title: connected as player %d; checking the host's scripts and shared files%s", s_me + 1,
           late ? " (the save folder is switched once they pass)" : "");
    hud_toast("Connected - checking the host's files ...");
}

/* A late join that ends before its checks passed (the host left, Shift+F10): the mode goes back off and
 * this PC plays its own saves again; its save folder was never switched. */
static void latejoin_abandon(const char *why)
{
    if (!(s_rejoinCheck & RJ_LATE)) return;
    scriptsync_rejoin_discard();
    quickjoin_cancel();
    sharedfiles_guest_abort();
    free(s_pendingPack); s_pendingPack = NULL;
    s_rejoinCheck = 0;
    s_guestSynced = 0;
    cfg.mode = MODE_OFF;
    snprintf(s_joinFailed, sizeof s_joinFailed, "%s", why);
    mp_log("joining from the title: %s before the checks passed; this PC plays its own saves again", why);
}

/* M_SHARELIST / M_SHAREFILE / M_FILE / M_SAVES while the checks run (handle_msg) */
static void rejoin_on_message(const uint8_t *msg, int len)
{
    char what[40], w[160];
    int r, late = (s_rejoinCheck & RJ_LATE) != 0;
    if (msg[0] == M_SHARELIST && (s_rejoinCheck & RJ_FILES)) {
        s_rejoinCheck &= ~RJ_FILES;
        if (!late && !sharedfiles_guest_same_list(msg, len)) { rejoin_refuse("the host shares other files than this game started with - restart the game to join it"); return; }
        if (late && !sharedfiles_guest_own_match(msg, len)) {
            /* the game reads them only when it starts (its loose-file index, tables loaded at boot): fetched
             * into the cache now, so the next start (which joins at boot) has them at once */
            int count = len >= (int)sizeof(MsgShareList) ? ((const MsgShareList *)msg)->count : 0;
            snprintf(s_rjRestart, sizeof s_rjRestart, "the host plays with %d shared mod file%s, which the game reads only when it starts - restart the game to join", count, count == 1 ? "" : "s");
            sharedfiles_guest_list(msg, len);
            if (sharedfiles_guest_pending()) {
                s_rejoinCheck |= RJ_FILESDL;
                s_rejoinAt = s_tick;
                mp_log("joining from the title: %s; downloading %d of them for the next start", s_rjRestart, sharedfiles_guest_pending());
                hud_toastf("Downloading the host's shared files for the next start (%d) ...", sharedfiles_guest_pending());
                return;
            }
            sharedfiles_guest_abort();
            snprintf(w, sizeof w, "%s (its files are here already)", s_rjRestart);
            rejoin_refuse(w);
            return;
        }
    } else if (msg[0] == M_SHAREFILE && (s_rejoinCheck & RJ_FILESDL)) {
        sharedfiles_guest_file(msg, len);
        s_rejoinAt = s_tick;
        if (sharedfiles_guest_pending()) return;
        sharedfiles_guest_abort();   /* in the cache for the next start; none of them in this game's index */
        snprintf(w, sizeof w, "%s (its files are downloaded)", s_rjRestart);
        rejoin_refuse(w);
        return;
    } else if (msg[0] == M_FILE && (s_rejoinCheck & RJ_SCRIPTS)) {
        if ((r = scriptsync_rejoin_answer(msg, len, what, sizeof what)) == 0) {
            snprintf(w, sizeof w, "the host's %s did not arrive intact - try again", what);
            rejoin_refuse(w);
            return;
        }
        if (r > 0 && !scriptsync_rejoin_pending()) s_rejoinCheck &= ~RJ_SCRIPTS;
    } else if (msg[0] == M_SAVES && (s_rejoinCheck & RJ_SAVES)) {
        s_rejoinCheck &= ~RJ_SAVES;   /* kept in s_pendingPack (handle_msg) until the folder is switched */
    } else return;
    rejoin_progress();
}

static int puppet_slot(int player);

/* Guest: another guest left the session (M_PEERLEFT from the host). Without it the other guests kept
 * the player in their list, and its mirrors waited for its stale presence before adopting. */
static void guest_other_left(int p, int reason)
{
    if (p < 1 || p >= MAX_PEERS || p == s_me) return;
    puppet_forget_peer(puppet_slot(p));
    companions_forget_peer(puppet_slot(p));
    monsters_forget_player(p);   /* a room it streamed is adopted here at once, as on the host */
    npcs_forget_player(p);
    world_player_left(p);        /* its switch touches */
    mp_log("player %d left (reason %d)", p + 1, reason);
    if (hud_player_name(p)[0]) hud_toastf("%s left", hud_player_name(p)); else hud_toastf("Player %d left", p + 1);
    hud_player_left(p);
    memset(&s_peer[p], 0, sizeof s_peer[p]);
}

static void handle_msg(int peer, uint8_t *msg, int len);
static int  s_msgReliable;   /* the message being handled came on the reliable channel */
static void host_morning(void);

/* Options changed (F9 window or the host's M_OPTIONS): apply them on the game thread. */
static void apply_options(void)
{
    static int applied = -1, wasGold = -1, wasMat = -1, wasShow = -1;
    static uint32_t sentSig = 0xFFFFFFFF;   /* hpscale: options_session_sig (bits and values) */
    int gold = options_get(OPT_SHARED_GOLD), mat = options_get(OPT_SHARED_MATERIALS), show = options_get(OPT_SHOW_PLAYERS), i;
    int sup = options_get(OPT_SHARED_SUPPLIES);
    static int wasSup = -1;
    int bin = options_get(OPT_SHARED_BIN);
    static int wasBin = -1;
    int resync = 0;
    if (options_version() == applied) return;
    applied = options_version();
    if (gold != wasGold) { ss_set_region_enabled(ss_region_index("gold"), gold); resync |= gold && wasGold == 0; }
    if (mat != wasMat) { ss_set_region_enabled(ss_region_index("lumber_stone"), mat); resync |= mat && wasMat == 0; }
    if (sup != wasSup) {
        ss_set_region_enabled(ss_region_index("compost"), sup);
        ss_set_region_enabled(ss_region_index("fodder"), sup);
        resync |= sup && wasSup == 0;
        wasSup = sup;
    }
    if (bin != wasBin) {
        ss_set_region_enabled(ss_region_index("shipping_bin"), bin);
        resync |= bin && wasBin == 0;
        wasBin = bin;
    }
    {   /* mapreveal: the minimap's explored maps (region minimap_revealed); back on = the host's full + the union */
        static int wasMap = -1;
        int map = options_get(OPT_SHARED_MAP);
        if (map != wasMap) { mapreveal_set_shared(map, wasMap); resync |= map && wasMap == 0; wasMap = map; }
    }
    if (show != wasShow && !show) for (i = 1; i <= PUPPET_MAX_PEERS; i++) { puppet_forget_peer(i); companions_forget_peer(i); }
    wasGold = gold; wasMat = mat; wasShow = show;
    pvp_set_enabled(options_get(OPT_FRIENDLY_FIRE));
    pvp_set_throw(options_get(OPT_THROW_ITEMS));
    monsters_set_loot_rule(options_get(OPT_KILLER_LOOT));
    if (cfg.mode == MODE_HOST && options_session_sig() != sentSig) {
        uint8_t m[sizeof(MsgOptionsEx)];
        int mn = options_session_msg(m, sizeof m);
        sentSig = options_session_sig();
        for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected) send_to(i, 1, m, mn);
        mp_log("options: gold %s, lumber/stone %s, compost/fodder %s, bin %s, friendly fire %s, sleep together %s", gold ? "shared" : "own",
               mat ? "shared" : "own", sup ? "shared" : "own", bin ? "shared" : "own", options_get(OPT_FRIENDLY_FIRE) ? "on" : "off", options_get(OPT_SLEEP_TOGETHER) ? "on" : "off");
        if (resync && world_ready()) for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_full(i);   /* sharing again: the host's amount */
    }
}

/* puppet.c numbers remote players 1..3. On a guest the host (player index 0) takes this guest's own
 * index, which no other player uses. */
static int puppet_slot(int player) { return player == 0 ? s_me : player; }
int puppet_slot_of_player(int player) { return puppet_slot(player); }   /* chests.c */
static int player_of_slot(int slot) { return cfg.mode == MODE_GUEST && slot == s_me ? 0 : slot; }

/* Friendly fire: a message for player `to` goes straight there from the host, through the host from
 * a guest. */
static void route(int to, const void *msg, int len)
{
    if (cfg.mode == MODE_HOST) send_to(to, 1, msg, len);
    else send_to(0, 1, msg, len);
}

/* emotes.c: this player's emote to everyone else (a guest sends it to the host, which relays it) */
void mp_emote_send(int icon)
{
    uint8_t m[3];
    int i;
    m[0] = M_EMOTE; m[1] = (uint8_t)s_me; m[2] = (uint8_t)icon;
    if (cfg.mode == MODE_GUEST) { if (s_guestSynced) send_to(0, 1, m, sizeof m); return; }
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 1, m, sizeof m);
}

/* chat.c: this player's chat line to everyone else (like mp_emote_send); mode=local: the echo says it back */
void mp_chat_send(const char *text, int len)
{
    uint8_t m[3 + CHAT_TEXT_BYTES];
    int i;
    if (len <= 0) return;
    if (len > CHAT_TEXT_BYTES - 1) len = CHAT_TEXT_BYTES - 1;
    if (cfg.mode == MODE_LOCAL) { chat_on_message(1, text, len); return; }
    m[0] = M_CHAT; m[1] = (uint8_t)s_me; m[2] = (uint8_t)len;
    memcpy(m + 3, text, len);
    if (cfg.mode == MODE_GUEST) { if (s_guestSynced) send_to(0, 1, m, 3 + len); return; }
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 1, m, 3 + len);
}
/* stats.c: this player's session stats to everyone else (like mp_emote_send) */
void mp_stats_send(const void *msg, int len)
{
    int i;
    if (cfg.mode == MODE_GUEST) { if (s_guestSynced) send_to(0, 1, msg, len); return; }
    if (cfg.mode == MODE_HOST) for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 1, msg, len);
}
int mp_chat_active(void) { return cfg.mode == MODE_LOCAL || (cfg.mode != MODE_OFF && s_netUp && mp_others_present()); }
int mp_chat_usable(void) { return cfg.mode != MODE_OFF; }   /* T opens the box, also alone (mode=off: never) */

/* Names (on change and every 5 s; the host also forwards the other guests' names, so a late joiner
 * learns everyone) and vitals (every 30 frames, and at once when the status conditions or the food buff
 * change) for the name tags and the player list. */
static void hud_frame(void)
{
    static uint32_t lastName;
    char nm[HUD_NAME_BYTES];
    int i, j, changed = hud_poll_local_name(nm);
    if (!s_netUp) return;
    if (changed || s_tick - lastName >= 300) {
        MsgName m;
        memset(&m, 0, sizeof m);
        m.type = M_NAME; m.from = (uint8_t)s_me; memcpy(m.name, nm, sizeof m.name);
        lastName = s_tick;
        if (cfg.mode == MODE_HOST) {
            for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected) send_to(i, 1, &m, sizeof m);
            for (j = 1; j < MAX_PEERS; j++) if (s_peer[j].connected && hud_player_name(j)[0]) {
                MsgName o;
                memset(&o, 0, sizeof o);
                o.type = M_NAME; o.from = (uint8_t)j;
                strncpy(o.name, hud_player_name(j), sizeof o.name - 1);
                for (i = 1; i < MAX_PEERS; i++) if (i != j && s_peer[i].connected) send_to(i, 1, &o, sizeof o);
            }
        } else send_to(0, 1, &m, sizeof m);
    }
    {
        static uint8_t lastAil;
        static uint16_t lastFood;
        HudVitals v;
        struct { MsgVitals b; VitalsExt x; } m;   /* M_VITALS + its status extension (vitals.h) */
        int got = hud_capture_vitals(&v);
        if (!(s_tick % 30 == 0 || (got && (v.ailments != lastAil || v.food_item != lastFood)))) return;
        if (!got) return;
        lastAil = v.ailments; lastFood = v.food_item;
        memset(&m, 0, sizeof m);
        m.b.type = M_VITALS; m.b.from = (uint8_t)s_me; m.b.room = v.room;
        m.b.hp = v.hp; m.b.hp_max = v.hp_max; m.b.rp = v.rp; m.b.rp_max = v.rp_max; m.b.in_field = v.in_field;
        vx_fill(&m.x, v.ailments, v.food_item, v.food_left);
        if (cfg.mode == MODE_HOST) { for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].connected) send_to(i, 0, &m, sizeof m); }
        else send_to(0, 0, &m, sizeof m);
    }
}

static void pvp_frame(void)
{
    PvpHit h;
    PvpResult r;
    pvp_tick();
    while (pvp_take_outgoing(&h)) {
        MsgPvpHit m;
        m.type = M_PVP_HIT; m.from = (uint8_t)s_me; m.to = (uint8_t)player_of_slot(h.victim); m.h = h;
        route(m.to, &m, sizeof m);
    }
    while (pvp_take_result(&r)) {
        MsgPvpResult m;
        m.type = M_PVP_RESULT; m.from = (uint8_t)s_me; m.to = (uint8_t)player_of_slot(r.attacker); m.r = r;
        route(m.to, &m, sizeof m);
    }
    {   /* partyheal: what my healing spells give another player (companions.c), routed like a hit */
        MsgPartyHeal m;
        while (companions_take_heal(&m)) {
            m.type = M_PVP_HEAL; m.from = (uint8_t)s_me; m.to = (uint8_t)player_of_slot(m.to);
            route(m.to, &m, sizeof m);
            if (cfg.mode == MODE_HOST) {   /* the other players draw the bursts on the healed one (companions_heal_visual) */
                int i;
                for (i = 1; i < MAX_PEERS; i++) if (i != m.to && s_peer[i].synced) send_to(i, 1, &m, sizeof m);
            }
        }
    }
    {   /* what a thrown item did to my player: to everyone (a guest's goes through the host) */
        MsgPvpNumbers m;
        int i;
        while (pvp_take_numbers(&m.n)) {
            m.type = M_PVP_NUMBERS; m.from = (uint8_t)s_me;
            if (cfg.mode == MODE_GUEST) send_to(0, 1, &m, sizeof m);
            else for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 1, &m, sizeof m);
        }
    }
}

static void release_held(void)
{
    struct Held *h = s_held, *n;
    s_held = NULL; s_heldTail = &s_held;
    for (; h; h = n) { n = h->next; handle_msg(0, h->msg, h->len); free(h->msg); free(h); }
}

void mp_lock_send(int peer, const void *msg, int len) { send_to(peer, 1, msg, len); }
void mp_ground_send(int peer, const void *msg, int len) { send_to(peer, 1, msg, len); }
void mp_ground_send_unreliable(int peer, const void *msg, int len) { send_to(peer, 0, msg, len); }   /* grounditems.c: items in flight (M_FLIGHT 53) */
/* grounditems.c: does player i share this PC's world right now (host: a synced guest; guest: the host)? */
int mp_peer_synced(int i)
{
    if (i < 0 || i >= MAX_PEERS || i == s_me) return 0;
    if (cfg.mode == MODE_GUEST) return i == 0 && s_guestSynced;
    return cfg.mode == MODE_HOST && s_peer[i].synced;
}
void mp_world_send(int peer, const void *msg, int len) { send_to(peer, 1, msg, len); }

/* "The night needs everyone in bed" (OPT_SLEEP_TOGETHER): tell this player when another one goes to bed or
 * gets up again (its PF_IN_BED in M_PLAYER), not around a night (PF_NIGHT, s_inNight) and not before both
 * sides are synced (a join's first state). */
static void bed_notice(int from, uint8_t was, uint8_t now)
{
    const char *nm;
    char who[40];
    if (!((was ^ now) & PF_IN_BED) || !options_get(OPT_SLEEP_TOGETHER) || s_inNight || ((was | now) & PF_NIGHT)) return;
    if (cfg.mode == MODE_HOST ? !s_peer[from].synced : !s_guestSynced) return;
    nm = hud_player_name(from);
    if (nm[0]) snprintf(who, sizeof who, "%s", nm); else snprintf(who, sizeof who, "Player %d", from + 1);
    if (now & PF_IN_BED) hud_toastf("%s went to bed: the night starts when everyone is in bed", who);
    else hud_toastf("%s got up again", who);
}

#define SAVESREQ_MS 10000
static DWORD s_savesReqAt[MAX_PEERS];      /* host: the last M_SAVESREQ answered per guest (secnet); 0 on connect */
static int   s_savesReqLogged[MAX_PEERS];

static void handle_msg(int peer, uint8_t *msg, int len)
{
    if (len < 1 || peer < 0 || peer >= MAX_PEERS) return;
    if (locks_on_message(peer, msg, len)) return;
    if (events_on_message(peer, msg, len)) return;
    if (world_on_message(peer, msg, len)) return;
    if (grounditems_on_message(peer, msg, len)) return;
    if (barnsync_on_message(peer, msg, len)) return;
    if (desync_on_message(peer, msg, len)) return;   /* M_SYNCCHK: desync checks (syncguard) */
    switch (msg[0]) {
    case M_PLAYER:
        if (len >= (int)sizeof(MsgPlayer)) {
            MsgPlayer *m = (MsgPlayer *)msg;
            int from = cfg.mode == MODE_HOST ? peer : m->from, i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_GUEST) s_peer[from].connected = 1;   /* another guest, relayed: until its M_PEERLEFT (F9 rows) */
            bed_notice(from, s_peer[from].flags, m->flags);
            s_peer[from].flags = m->flags;
            s_peer[from].room = m->st.map;
            s_peer[from].lastState = GetTickCount();
            if (cfg.mode == MODE_HOST) {   /* relay to the other guests */
                /* not from an unsynced guest (it just loaded another save or went to the title while
                 * its state was on the way): the others would show it standing in their world */
                if (!s_peer[peer].synced) break;
                m->from = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 0, m, len);
            } else if (!s_guestSynced) break;
            if (options_get(OPT_SHOW_PLAYERS)) {
                puppet_update(puppet_slot(from), &m->st);
                bodysfx_receive(puppet_slot(from), m->st.seq, len > (int)sizeof(MsgPlayer) ? msg + sizeof(MsgPlayer) : NULL,
                                len - (int)sizeof(MsgPlayer));
            }
        }
        break;
    case M_LOADED:
        if (cfg.mode == MODE_HOST && len >= (int)sizeof(MsgLoaded)) {
            int16_t slot = ((MsgLoaded *)msg)->slotFile;
            /* a resync: the guest stays in this world (its box screen may be open, its companions out, its
             * rooms streamed), so it keeps what it holds here and only the snapshot is redone. Released
             * like a load, its open box became free to the others while its own PC still held it. */
            int resync = len > (int)sizeof(MsgLoaded) && (msg[sizeof(MsgLoaded)] & ML_RESYNC)
                         && s_peer[peer].synced && slot == s_peer[peer].slotFile;
            s_peer[peer].slotFile = slot;
            s_peer[peer].synced = 0;
            if (!resync) {
                s_peer[peer].place = 0;
                locks_player_reloaded(peer, s_peer[peer].slotFile < 0); events_player_left(peer); desync_player_left(peer);
                world_player_left(peer); companions_return_monsters(puppet_slot(peer));
                npcs_forget_player(peer);
                monsters_forget_player(peer);   /* a room it streamed is adopted now, not after its states go stale */
            }
            grounditems_player_left(peer, 0);   /* a resync too: the guest pauses its sharing and enters again (DESIGN section 5) */
            ss_peer_leave(peer - 1);
            ss_peer_join(peer - 1);
            PEER_LOG(peer, "player %d %s", peer + 1, resync ? "asks for the world again" : s_peer[peer].slotFile < 0 ? "is at the title" : "loaded a save");   /* secrelay: rate-limited */
            host_check_sync(peer);
        }
        break;
    case M_PAYLOAD:
        if (len >= (int)sizeof(MsgPayload)) {
            MsgPayload *m = (MsgPayload *)msg;
            if (m->p.version != GUEST_PAYLOAD_VERSION) break;   /* M_PAYLOAD: the current version only */
            if (cfg.mode == MODE_HOST) {
                GuestPayload *k;
                if (!s_peer[peer].synced) { PEER_LOG(peer, "player %d sent its character while not in this world; ignored", peer + 1); break; }
                if ((k = known_payload(s_peer[peer].guestId, 1)) != NULL) *k = m->p;
                else PEER_LOG(peer, "player %d: no room for its character; not saved", peer + 1);
            } else if (m->guestId == cfg.guest_id) {
                s_hostPayload = m->p;
                s_haveHostPayload = 1;
            }
        }
        break;
    case M_FULL:
        if (cfg.mode == MODE_GUEST && len >= (int)sizeof(MsgFull)) {
            MsgFull *m = (MsgFull *)msg;
            if (s_inNight && !s_nightDoneLocal) {   /* our own night first, then the host's result */
                struct Held *h = (struct Held *)malloc(sizeof *h);
                uint8_t *c = (uint8_t *)malloc(len);
                int held = 0;
                struct Held *k;
                for (k = s_held; k; k = k->next) held++;
                if (held >= HELD_MAX && s_held) {   /* secnet: a host sending fulls all night cannot grow this without end */
                    k = s_held;
                    if (!(s_held = k->next)) s_heldTail = &s_held;
                    free(k->msg); free(k);
                    NG_LOG_LIMITED("night: more than %d snapshots held; the oldest dropped", HELD_MAX);   /* secrelay: from the host, rate-limited */
                }
                if (h && c) { memcpy(c, msg, len); h->msg = c; h->len = len; h->next = NULL; *s_heldTail = h; s_heldTail = &h->next; }
                else { free(h); free(c); }
                return;
            }
            if (!world_ready()) break;
            guest_apply_self_now();
            s_applyingFull = 1;
            if (s_inNight) ss_apply_full(msg + sizeof *m, len - (int)sizeof *m);   /* the morning replaces this PC's own night */
            else {
                /* sceneresults: what this PC changed and did not send yet (a scene's flags and story progress,
                 * gold) is kept on top of the full wherever the host did not change it, and goes out with the
                 * next collect (the host's day change, a resync, the resync after a lone night) */
                const ss_stats *st = ss_get_stats();
                uint32_t kept = st ? st->kept : 0;
                /* daybugs: the clock is never kept over a full (as before sceneresults: a full's clock is copied
                 * raw). Kept, a guest whose own night or a scene had moved it to a later day sent that day back
                 * and the host ran a second day for one night; only the lone night's resync agreed it before */
                ss_region_agree(ss_region_index("clock"));
                ss_apply_full_keep_local(msg + sizeof *m, len - (int)sizeof *m);
                if (st && st->kept != kept) mp_log("world: %u change(s) of yours kept over the host's snapshot", st->kept - kept);
            }
            s_loneResync = 0;
            s_applyingFull = 0;
            world_on_full_applied();
            mapreveal_on_full_applied();     /* mapreveal: this player's maps explored while unshared join the host's */
            grounditems_on_full_applied();   /* its ground follows the host's list (DESIGN.md section 5, Ground items) */
            desync_on_full_applied();        /* a desync check once it has settled (syncguard) */
            ship_pending_bin();
            s_night = m->night;
            s_guestSynced = 1;
            if (s_inNight) { s_inNight = 0; s_nightDoneLocal = 0; s_myFlags &= (uint8_t)~(PF_IN_BED | PF_NIGHT); s_bedArmed = 0; mp_log("night %u: the host's morning applied", s_night); }
            else {
                s_myFlags &= (uint8_t)~PF_NIGHT;   /* PF_IN_BED: sleep.c while its bed is still waiting (mp_bed_night_passed) */
                mp_log("synced with the host's world (night %u)%s", s_night,
                       s_bedArmed && s_night != s_bedNight ? "; the night passed while you were in bed" : "");
            }
        }
        break;
    case M_DELTA:
        if (s_inNight) {
            /* a guest's own night: the post-night snapshot replaces whatever this was. The host's night
             * (sceneresults): what an awake guest changes meanwhile is held and applied just before the
             * morning's rebaseline, so it is in the morning (dropped, gold spent then was free and a scene's
             * flags were lost) */
            if (cfg.mode == MODE_HOST && s_peer[peer].synced && ss_defer_from_peer(peer - 1, msg + 1, len - 1) < 0)
                PEER_LOG(peer, "player %d: a world update during the night could not be kept", peer + 1);   /* secrelay: rate-limited */
            break;
        }
        if (cfg.mode == MODE_HOST) {
            if (s_peer[peer].synced && world_ready() && ss_apply_from_peer(peer - 1, msg + 1, len - 1) < 0)
                PEER_LOG(peer, "player %d sent a malformed world update", peer + 1);   /* secrelay: rate-limited */
        } else if (s_guestSynced && world_ready()) {
            ss_apply(msg + 1, len - 1, 1);
        }
        break;
    case M_PVP_HIT:
    case M_PVP_RESULT:
        if (len >= (int)(msg[0] == M_PVP_HIT ? sizeof(MsgPvpHit) : sizeof(MsgPvpResult))) {
            uint8_t from = cfg.mode == MODE_HOST ? (uint8_t)peer : msg[1], to = msg[2];
            if (from >= MAX_PEERS || from == s_me) break;   /* the slot indexes puppet and pvp tables */
            if (cfg.mode == MODE_HOST && !s_peer[peer].synced) break;   /* a hit from outside this world */
            if (to != s_me) {   /* host: pass it on */
                if (cfg.mode == MODE_HOST && to < MAX_PEERS && to != peer && s_peer[to].synced) {   /* secnet: relayed at its own size */
                    msg[1] = from;
                    send_to(to, 1, msg, msg[0] == M_PVP_HIT ? (int)sizeof(MsgPvpHit) : (int)sizeof(MsgPvpResult));
                }
                break;
            }
            if (msg[0] == M_PVP_HIT) pvp_apply_incoming(&((MsgPvpHit *)msg)->h, puppet_slot(from));
            else pvp_show_result(puppet_slot(from), &((MsgPvpResult *)msg)->r);
        }
        break;
    case M_MONSTER:
        if (len >= 8) {
            int from = cfg.mode == MODE_HOST ? peer : msg[2], i;
            uint16_t room = *(uint16_t *)(msg + 4);
            if (from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {   /* relay to the other guests on that room */
                /* not from an unsynced guest: the monsters of its own world (a guest streams its rooms
                 * from the moment it loads, synced or not) would take the room's authority here */
                if (!s_peer[peer].synced) break;
                msg[2] = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++)
                    if (i != peer && s_peer[i].synced && s_peer[i].room == room) send_to(i, s_msgReliable, msg, len);   /* same channel it came on (a handoff's last states are reliable) */
            }
            monsters_on_message(from, msg, len);
        }
        break;
    case 30:   /* M_CHESTS (chests.c): maze chests of a place, like M_MONSTER relayed to that room */
        if (len >= 12) {
            int from = cfg.mode == MODE_HOST ? peer : msg[2], i;
            uint16_t room = *(uint16_t *)(msg + 4);
            if (from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {
                if (!s_peer[peer].synced) break;   /* another world's chests (see M_MONSTER) */
                msg[2] = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++)
                    if (i != peer && s_peer[i].synced && s_peer[i].room == room) send_to(i, s_msgReliable, msg, len);
            }
            chests_on_message(from, msg, len);
        }
        break;
    case M_ORDER:   /* requests.c: a guest's Prince Point order the host applies (host-only state) */
        if (cfg.mode == MODE_HOST && s_peer[peer].synced) requests_on_message(peer, msg, len);
        break;
    case M_PVP_HEAL:   /* partyheal: another player's healing spell reached my player / companions (M_PVP_HIT's routing) */
        if (len >= (int)sizeof(MsgPartyHeal)) {
            uint8_t from = cfg.mode == MODE_HOST ? (uint8_t)peer : msg[1], to = msg[2];
            if (from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST && !s_peer[peer].synced) break;
            if (to != s_me) {   /* host: pass it on (to the target, and a copy to the others); a third player: the bursts */
                if (cfg.mode == MODE_HOST && to < MAX_PEERS && to != peer) {
                    int i;
                    msg[1] = from;
                    for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 1, msg, (int)sizeof(MsgPartyHeal));   /* secnet: its own size */
                }
                if (to < MAX_PEERS) companions_heal_visual(puppet_slot(from), puppet_slot(to), &((MsgPartyHeal *)msg)->h);
                break;
            }
            companions_apply_heal(puppet_slot(from), &((MsgPartyHeal *)msg)->h);
        }
        break;
    case M_PVP_NUMBERS:
        if (len >= (int)sizeof(MsgPvpNumbers)) {
            int from = cfg.mode == MODE_HOST ? peer : msg[1], i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {
                msg[1] = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 1, msg, (int)sizeof(MsgPvpNumbers));   /* secnet: its own size */
            }
            pvp_show_numbers(puppet_slot(from), &((MsgPvpNumbers *)msg)->n);
        }
        break;
    case M_EMOTE:
        if (len >= 3) {
            int from = cfg.mode == MODE_HOST ? peer : msg[1], i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {
                msg[1] = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 1, msg, 3);   /* secnet: the 3 bytes an emote is */
            }
            emotes_on_message(puppet_slot(from), msg[2]);
        }
        break;
    case M_STATS:   /* stats.c: another player's session stats (relayed like M_EMOTE) */
        if (len >= 5) {
            int from = cfg.mode == MODE_HOST ? peer : msg[1], i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {
                if (!s_peer[peer].synced) break;
                msg[1] = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 1, msg, len);
            }
            stats_on_message(from, msg, len);
        }
        break;
    case M_CHAT:
        if (len >= 3 && len >= 3 + msg[2]) {
            int from = cfg.mode == MODE_HOST ? peer : msg[1], i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {
                msg[1] = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 1, msg, 3 + msg[2]);   /* secnet: the line, not what trails it */
            }
            if (msg[2] && msg[3] == (uint8_t)FL_WIRE_MARK) fault_on_remote(from, (const char *)msg + 3, msg[2]);
            else chat_on_message(from, (const char *)msg + 3, msg[2]);
        }
        break;
    case M_PLACE:
        if (len >= (int)sizeof(MsgPlace)) {
            MsgPlace *m = (MsgPlace *)msg;
            int from = cfg.mode == MODE_HOST ? peer : m->from, i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            s_peer[from].place = m->place;
            if (cfg.mode == MODE_HOST) {
                /* an unsynced guest's maze run is its own world's: it must not decide the host's */
                if (!s_peer[peer].synced) break;
                m->from = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 1, m, len);
            }
            monsters_on_place(from, msg, len);
        }
        break;
    case M_NPC:
        if (len >= (int)sizeof(NpcMsgHdr)) {
            int from = cfg.mode == MODE_HOST ? peer : msg[2], i;
            uint16_t room = *(uint16_t *)(msg + 4);
            if (from >= MAX_PEERS) break;   /* secnet: a guest reads the sender from the message; it indexes npcs.c's tables */
            if (cfg.mode == MODE_HOST) {
                msg[2] = (uint8_t)peer;
                if (!s_peer[peer].synced) break;
                if (msg[1] == NK_STATES || msg[1] == NK_BUSY)   /* by room, on the channel it came on; NK_PARTY is for the host only */
                    for (i = 1; i < MAX_PEERS; i++)
                        if (i != peer && s_peer[i].synced && s_peer[i].room == room) send_to(i, s_msgReliable, msg, len);
            } else if (!s_guestSynced) break;
            npcs_on_message(from, msg, len);
        }
        break;
    case M_COMPANIONS:
        if (len >= COMP_MSG_HDR) {
            MsgCompanions *m = (MsgCompanions *)msg;
            int from = cfg.mode == MODE_HOST ? peer : m->from, i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            if (cfg.mode == MODE_HOST) {   /* relay to the other guests (not an unsynced guest's, see M_PLAYER) */
                if (!s_peer[peer].synced) break;
                m->from = (uint8_t)peer;
                for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].synced) send_to(i, 0, m, len);
            } else if (!s_guestSynced) break;
            if (options_get(OPT_SHOW_PLAYERS)) companions_on_message(puppet_slot(from), m, len);
        }
        break;
    case M_NAME:
        if (len >= (int)sizeof(MsgName)) {
            MsgName *m = (MsgName *)msg;
            int from = cfg.mode == MODE_HOST ? peer : m->from, i;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            m->name[sizeof m->name - 1] = 0;
            if (strcmp(hud_player_name(from), m->name)) PEER_TOAST(from, "%s is Player %d", m->name, from + 1);   /* secrelay: a name changed in every message would flood toasts */
            hud_set_player(from, puppet_slot(from), m->name);
            if (cfg.mode == MODE_HOST) { m->from = (uint8_t)peer; for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].connected) send_to(i, 1, m, (int)sizeof *m); }   /* secnet: its own size */
        }
        break;
    case M_VITALS:
        if (len >= (int)sizeof(MsgVitals)) {
            MsgVitals *m = (MsgVitals *)msg;
            int from = cfg.mode == MODE_HOST ? peer : m->from, i;
            HudVitals v;
            VitalsExt x;
            if (from < 0 || from >= MAX_PEERS || from == s_me) break;
            memset(&v, 0, sizeof v);
            v.hp = m->hp; v.hp_max = m->hp_max; v.rp = m->rp; v.rp_max = m->rp_max; v.room = m->room; v.in_field = m->in_field;
            vx_read(msg, len, (int)sizeof(MsgVitals), &x);   /* an older sender has none: no conditions shown */
            v.ailments = x.ailments; v.food_item = x.food_item; v.food_left = x.food_left;
            hud_set_player(from, puppet_slot(from), NULL);
            hud_set_vitals(from, &v);
            if (cfg.mode == MODE_HOST) { m->from = (uint8_t)peer; for (i = 1; i < MAX_PEERS; i++) if (i != peer && s_peer[i].connected) send_to(i, 0, m, len); }
        }
        break;
    case M_OPTIONS:
        if (cfg.mode == MODE_GUEST && len >= (int)sizeof(MsgOptions)) {
            options_apply_session_msg(msg, len);   /* hpscale: bits + values */
            apply_options();   /* before any snapshot that follows */
            PEER_LOG(peer, "host options received (%08X)", ((MsgOptions *)msg)->bits);   /* secrelay: rate-limited */
        }
        break;
    case M_SAVED:
        if (cfg.mode == MODE_HOST && peer > 0) {
            const char *nm = hud_player_name(peer);
            PEER_LOG(peer, "player %d used its save menu; its character is written at the host's next save", peer + 1);   /* secrelay: rate-limited */
            if (nm[0]) PEER_TOAST(peer, "%s saved - save the game to keep their progress", nm);
            else PEER_TOAST(peer, "Player %d saved - save the game to keep their progress", peer + 1);
        }
        break;
    case M_HOSTSTATE:
        if (cfg.mode == MODE_GUEST && len >= (int)sizeof(MsgHostState)) {
            const MsgHostState *hs = (const MsgHostState *)msg;
            /* The host left its world (its title, or a load). The world was the host's, and the host now ignores
             * this PC (every guest unsynced, its character dropped): played on, nothing counted and nothing said
             * so, and the host's next load handed this PC a full snapshot while its character kept the solo
             * stretch (2026-10-30). Back to the title as when the host quits; Story Mode joins its next world. */
            if (s_haveHostState && s_hostState.in_world && !hs->in_world && s_worldLoaded && guest_plays_host_world() && !s_toTitle) {
                s_toTitle = 1;
                mp_log("the host left its world; back to the title (the world was the host's)");
                hud_toast("The host went back to the title. Press Story Mode once the host is back in its world.");
            }
            s_hostState = *hs;
            s_haveHostState = 1;
            PEER_LOG(peer, "host state: %s, slot file %d; my copy is %s", s_hostState.in_world ? "in the world" : "not in a world",
                     s_hostState.slot_file, guest_copy_current() ? "current" : "missing or older");   /* secrelay: rate-limited */
        }
        break;
    case M_APSESSION:  /* the host's Archipelago session (apsession.c); applied once the join's checks pass */
        if (cfg.mode == MODE_GUEST && peer == 0) apsession_guest_msg(msg, len);
        break;
    case M_SHAREREQ:  /* a joining guest asks for files it does not have (sharedfiles.c) */
        if (cfg.mode == MODE_HOST && peer > 0) sharedfiles_host_request(peer, msg, len);
        break;
    case M_FILEREQ:   /* a guest at boot: is its script file the host's? (scriptsync.c) */
        if (cfg.mode == MODE_HOST && peer > 0) scriptsync_host_request(peer, msg, len);
        break;
    case M_SAVESREQ:
        if (cfg.mode == MODE_HOST && peer > 0) {
            int n;
            MsgHostState hs;
            uint8_t *pack;
            /* secnet: one byte in, the whole save folder out: at most one every SAVESREQ_MS per guest (a
             * guest asks at most every 30 s, mp_quickjoin_fetch; its connect sends the folder anyway) */
            if (s_savesReqAt[peer] && GetTickCount() - s_savesReqAt[peer] < SAVESREQ_MS) {
                if (!s_savesReqLogged[peer]) mp_log("player %d asks for the save folder again too soon; ignored", peer + 1);
                s_savesReqLogged[peer] = 1;
                break;
            }
            s_savesReqAt[peer] = GetTickCount();
            s_savesReqLogged[peer] = 0;
            pack = pack_host_saves(&n);
            if (pack) { send_to(peer, 1, pack, n); free(pack); }
            host_state_build(&hs);   /* and the matching state after it */
            send_to(peer, 1, &hs, sizeof hs);
            mp_log("player %d asked for the save folder again", peer + 1);
        }
        break;
    case M_SAVES:   /* a refresh (the first one arrives inside guest_join): written at the title only */
        if (cfg.mode == MODE_GUEST && len >= 5) {
            uint8_t *c = (uint8_t *)malloc(len);
            if (!c) break;
            memcpy(c, msg, len);
            free(s_pendingPack);
            s_pendingPack = c;
            s_pendingPackLen = len;
            PEER_LOG(peer, "quick join: the host's save folder arrived (%d bytes)%s", len, s_worldLoaded ? "; kept until the title"
                     : !guest_plays_host_world() ? "; kept until the save folder is switched" : "");   /* secrelay: rate-limited */
            if (s_rejoinCheck && peer == 0) rejoin_on_message(msg, len);   /* a join from the title waits for it */
            guest_apply_pack();
        }
        break;
    case M_TEXT:
        PEER_LOG(peer, "%s: %.*s", peer == 0 ? "host" : "a guest", len - 1 < 200 ? len - 1 : 200, (const char *)msg + 1);   /* secnet: a line, not megabytes into the log; secrelay: nor a line per message */
        if (cfg.mode == MODE_GUEST) s_guestSynced = 0;
        break;
    case M_CLOCKSET:
        if (len >= (int)sizeof(MsgClockSet) && (cfg.mode == MODE_HOST ? s_peer[peer].synced : (peer == 0 && s_guestSynced)))
            on_clockset(peer, (const MsgClockSet *)msg);
        break;
    case M_PEERLEFT:   /* another guest left: forget it here as the host did */
        if (cfg.mode == MODE_GUEST && peer == 0 && len >= (int)sizeof(MsgPeerLeft))
            guest_other_left(((MsgPeerLeft *)msg)->player, ((MsgPeerLeft *)msg)->reason);
        break;
    case M_SHARELIST:  /* at boot these arrive inside guest_join; later only when joining from the title */
    case M_SHAREFILE:
    case M_FILE:
        if (cfg.mode == MODE_GUEST && peer == 0) rejoin_on_message(msg, len);
        break;
    }
}

/* Network events taken out of the queue while the guest waited at boot (scriptsync.c): handled by
 * the next pump_network, in order, before anything newer. */
#define DEFER_MAX 256
static NetEvent s_deferred[DEFER_MAX];
static int      s_deferredN;
static uint64_t share_backlog(int peer)   /* sharedfiles.c (secnet): reliable bytes queued for that peer */
{
    NetStats st;
    return net_stats(peer, &st) ? st.queuedBytes : 0;
}
void mp_defer_event(const NetEvent *ev)
{
    /* unreliable messages (vitals, positions) are stale by then, and over a 3-minute script wait they
     * would fill the queue and push out the reliable ones that follow */
    if (ev->type == NET_EV_MSG && !ev->reliable) { net_free(ev->data); return; }
    if (s_deferredN < DEFER_MAX) s_deferred[s_deferredN++] = *ev;
    else { net_free(ev->data); mp_log("network: deferred queue full; a message was dropped"); }
}
static int next_event(NetEvent *ev)
{
    static int at;
    if (at < s_deferredN) { *ev = s_deferred[at++]; if (at == s_deferredN) at = s_deferredN = 0; return 1; }
    return net_poll(ev);
}
void mp_send(int peer, int reliable, const void *msg, int len) { send_to(peer, reliable, msg, len); }
int  mp_guest_link_up(void) { return cfg.mode == MODE_GUEST && s_netUp && s_peer[0].connected; }
int  mp_scripts_line(char *buf, int n) { return cfg.mode == MODE_GUEST && scriptsync_status(buf, n); }
int  mp_files_line(char *buf, int n) { return cfg.mode == MODE_GUEST && sharedfiles_status(buf, n); }

/* Guest: the host left while this PC played its world. The world was the host's (its saves, its
 * clock), so the guest leaves it too: back to the title as script op 697
 * (Script_VMOp_BeginReturnToTitleViaAppRelaunch +0x2201A0) does it, without its save. */
#define RVA_g_appLaunchMode 0xE70484   /* u16: 2 = relaunch into the title */
static void guest_leave_world_tick(void)
{
    uint8_t *mt, *w;
    if (!s_toTitle) return;
    if (!s_worldLoaded) { s_toTitle = 0; return; }
    if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FADE) return;   /* a transition runs: next frame */
    mt = RF4V(uint8_t *, RVA_g_gameMainTask);
    w = mt ? *(uint8_t **)(mt + TASK_WORK_BUFFER) : NULL;
    if (!w) return;
    RF4V(uint16_t, RVA_g_appLaunchMode) = 2;
    *(uint32_t *)(w + MAINWORK_FLAGS) |= 2;
    s_toTitle = 0;
    mp_log("back to the title: the host left");
}

/* ------------------------------------------------------------------ relay budget (secrelay)
 *
 * Host: what one guest's messages may make it handle and pass on to the other guests, per second
 * (relaybudget.h; DESIGN.md section 21.3). Checked as each message comes out of the queue, before
 * handle_msg and every module it calls (several relay too: barnsync.c, grounditems.c, world.c, npcs.c).
 * Over the budget an unreliable message is dropped (logged at most every 5 s); a reliable one, and
 * every reliable one after it while any wait, goes into this guest's backlog in order and is handled
 * by relay_drain as the budget refills. A backlog that has not emptied for RB_BACKLOG_MS, or holds
 * more than RB_BACKLOG_BYTES / RB_BACKLOG_MSGS, drops the guest's link. Honest play stays far below
 * it (relaybudget.h has the count), so nothing waits then and nothing changes. */
typedef struct RelayItem { struct RelayItem *next; uint8_t *data; int len; } RelayItem;
typedef struct {
    RbPeer     b;
    RelayItem *head, *tail;
    int        n;
    uint64_t   bytes;
    DWORD      since;                  /* when the backlog last became non-empty */
    uint32_t   dropped, droppedBytes;  /* unreliable messages over the budget since the last line */
    DWORD      dropLogAt;
    int        kicked;                 /* its link was dropped for its backlog: ignored until its DISCONNECT */
} RelayPeer;
static RelayPeer s_relay[MAX_PEERS];

static int relay_class(uint8_t type)
{
    switch (type) {
    /* session messages, not relayed, each with its own limit or its own cost check: M_LOADED (the full
     * snapshot budget), M_SAVESREQ (SAVESREQ_MS), M_SHAREREQ / M_FILEREQ (sharedfiles.c / scriptsync.c),
     * M_SYNCCHK (desync.c, 500 ms), and the two large ones an honest guest sends in bursts: M_DELTA (its
     * world changes; the host applies them, it never relays the bytes) and M_PAYLOAD (its character) */
    case M_LOADED: case M_SAVESREQ: case M_SHAREREQ: case M_FILEREQ: case M_SYNCCHK: case M_DELTA: case M_PAYLOAD:
        return RB_EXEMPT;
    case M_CHAT: case M_EMOTE: case M_NAME: case M_SAVED:   /* typed or clicked by a person */
        return RB_HUMAN;
    }
    return RB_GAME;
}

static void relay_reset(int i)
{
    RelayItem *it, *nx;
    for (it = s_relay[i].head; it; it = nx) { nx = it->next; net_free(it->data); free(it); }
    memset(&s_relay[i], 0, sizeof s_relay[i]);
}

static void relay_kick(int i, const char *why, DWORD now)
{
    mp_log("player %d: %s (%d reliable messages, %llu bytes waiting for %lu ms; budget %d messages / %u KB a second); "
           "its link is dropped", i + 1, why, s_relay[i].n, (unsigned long long)s_relay[i].bytes,
           (unsigned long)(now - s_relay[i].since), RB_REL_MSGS, RB_REL_BYTES >> 10);
    hud_toastf("Player %d sent more than the host can pass on - disconnected", i + 1);
    relay_reset(i);
    s_relay[i].kicked = 1;
    net_drop(i, NET_BYE_REMOTE);   /* its DISCONNECT follows as for any leave */
}

static void relay_check(int i, DWORD now)
{
    RelayPeer *q = &s_relay[i];
    if (!q->head) return;
    if (q->bytes > RB_BACKLOG_BYTES || q->n > RB_BACKLOG_MSGS) relay_kick(i, "too many messages over its budget", now);
    else if (now - q->since > RB_BACKLOG_MS) relay_kick(i, "over its message budget for too long", now);
}

/* 1 = the event was taken (dropped, or queued: ev->data then belongs to the backlog and is NULL) */
static int relay_gate(int i, NetEvent *ev)
{
    RelayPeer *q = &s_relay[i];
    DWORD now = GetTickCount();
    RelayItem *it;
    int cls;
    if (q->kicked) return 1;
    if (ev->len < 1) return 0;   /* handle_msg refuses it */
    cls = relay_class(ev->data[0]);
    if (!ev->reliable) {
        if (rb_admit(&q->b, now, cls, 0, (uint32_t)ev->len)) return 0;
        q->dropped++; q->droppedBytes += (uint32_t)ev->len;
        if (!q->dropLogAt || now - q->dropLogAt >= 5000) {
            mp_log("player %d: over its message budget (%d unreliable messages / %u KB a second): %u message(s), %u bytes dropped",
                   i + 1, RB_UNREL_MSGS, RB_UNREL_BYTES >> 10, q->dropped, q->droppedBytes);
            q->dropLogAt = now ? now : 1; q->dropped = q->droppedBytes = 0;
        }
        return 1;
    }
    if (!q->head && rb_admit(&q->b, now, cls, 1, (uint32_t)ev->len)) return 0;
    if ((it = (RelayItem *)malloc(sizeof *it)) == NULL) return 0;   /* no memory: handled now, as before */
    it->data = ev->data; it->len = ev->len; it->next = NULL;
    ev->data = NULL;
    if (q->head) q->tail->next = it;
    else {
        q->head = it; q->since = now;
        PEER_LOG(i, "player %d: over its message budget (%d reliable messages / %u KB a second); its messages wait",
                 i + 1, RB_REL_MSGS, RB_REL_BYTES >> 10);
    }
    q->tail = it;
    q->n++; q->bytes += (uint64_t)it->len;
    relay_check(i, now);
    return 1;
}

/* every pump_network, before new events: the waiting messages the budget lets through, in order */
static void relay_drain(void)
{
    int i;
    for (i = 1; i < MAX_PEERS; i++) {
        RelayPeer *q = &s_relay[i];
        DWORD now = GetTickCount();
        while (q->head && !q->kicked && rb_admit(&q->b, now, relay_class(q->head->data[0]), 1, (uint32_t)q->head->len)) {
            RelayItem *it = q->head;
            if (!(q->head = it->next)) q->tail = NULL;
            q->n--; q->bytes -= (uint64_t)it->len;
            s_msgReliable = 1;
            handle_msg(i, it->data, it->len);
            net_free(it->data);
            free(it);
        }
        if (q->head) relay_check(i, now);
        else if (q->since) {
            PEER_LOG(i, "player %d: its waiting messages are through after %lu ms", i + 1, (unsigned long)(now - q->since));
            q->since = 0;
        }
    }
}

/* Host: a guest is a player from here (joinapprove: once its password and the host's approval passed,
 * joinauth.c): the world goes to it (DESIGN.md section 3 "Join", step 3). */
static void host_admit(int i, const uint8_t *blob, int len)
{
    int n;
    uint8_t *pack;
    memset(&s_peer[i], 0, sizeof s_peer[i]);
    if (len >= (int)sizeof(JoinBlob)) s_peer[i].guestId = ((const JoinBlob *)blob)->guestId;
    s_peer[i].connected = 1;
    s_peer[i].slotFile = -1;
    ss_peer_join(i - 1);
    mp_log("player %d joined (id %016llX)", i + 1, (unsigned long long)s_peer[i].guestId);
    hud_toastf("Player %d joined", i + 1);
    if (len >= (int)sizeof(JoinBlob) && ((const JoinBlob *)blob)->build != version_id()) {   /* let through by an override */
        const JoinBlob *jb = (const JoinBlob *)blob;
        char w[160], who[32];
        snprintf(who, sizeof who, "%.24s", jb->name[0] ? jb->name : "the guest");
        version_warning(w, sizeof w, version_id(), version_label(), who, jb->build, jb->label);
        mp_log("player %d: %s", i + 1, w);
        hud_toast(w);
    }
    {
        uint8_t mo[sizeof(MsgOptionsEx)];   /* hpscale: bits + values */
        int mon = options_session_msg(mo, sizeof mo);
        send_to(i, 1, mo, mon);
    }
    s_savesReqAt[i] = 0; s_savesReqLogged[i] = 0;   /* secnet: a new link starts its own request limits */
    relay_reset(i); memset(&s_fullBudget[i], 0, sizeof s_fullBudget[i]); s_fullWaiting[i] = 0;   /* secrelay: and budgets */
    scriptsync_host_peer_joined(i);
    sharedfiles_host_list(i);   /* before the saves: the guest waits for both */
    apsession_host_peer_joined(i);   /* before the saves too: the guest's patch-bundle mount waits on it */
    if ((pack = pack_host_saves(&n)) != NULL) { send_to(i, 1, pack, n); free(pack); }
    {   /* where the host is (quick join), after the folder */
        MsgHostState hs;
        host_state_build(&hs);
        send_to(i, 1, &hs, sizeof hs);
    }
}

/* joinapprove: what a guest sent while it waited to be let in (joinauth.c keeps the reliable ones) */
static void host_replay(int peer, uint8_t *msg, int len)
{
    s_msgReliable = 1;
    handle_msg(peer, msg, len);
}

/* Guest joining from the title: the host's M_JOINSTATE (joinauth.c) */
static void guest_join_state(const uint8_t *msg, int len)
{
    char why[64];
    int st = joinauth_guest_state(msg, len, why, sizeof why);
    if (st == JS_WAITING) hud_toast("Connected - waiting for the host to accept you ...");
    else if (st == JS_ADMITTED) hud_toast("The host let you in");
    else if (st == JS_DENIED) {
        s_lateRefused = 1;   /* no automatic tries: they would be refused again or ask the host again */
        rejoin_refuse(why);
    }
}

static void pump_network(void)
{
    NetEvent ev;
    if (!s_netUp) return;
    if (cfg.mode == MODE_HOST) relay_drain();   /* secrelay: what waited for the budget, first */
    while (next_event(&ev)) {
        int i = ev.peer;
        if (i < 0 || i >= MAX_PEERS) { net_free(ev.data); continue; }
        if (ev.type == NET_EV_DISCONNECT && cfg.mode == MODE_HOST) relay_reset(i);   /* secrelay: its backlog goes with it */
        if (ev.type == NET_EV_CONNECT && cfg.mode == MODE_HOST) {
            if (joinauth_host_connect(i, ev.data, ev.len)) host_admit(i, ev.data, ev.len);   /* joinapprove: else it waits (joinauth_tick admits) */
        } else if (ev.type == NET_EV_DISCONNECT && cfg.mode == MODE_HOST && joinauth_host_disconnect(i)) {
            ;   /* joinapprove: it was never let in, so no player leaves */
        } else if (ev.type == NET_EV_DISCONNECT) {
            s_peer[i].connected = 0;
            s_peer[i].synced = 0;
            if (cfg.mode == MODE_HOST && i > 0 && s_pauseFrom == i) clock_pause_end("its player left");
            if (cfg.mode == MODE_HOST && i > 0) { ss_peer_leave(i - 1); desync_player_left(i); locks_player_left(i); events_player_left(i); world_player_left(i); grounditems_player_left(i, 1); sharedfiles_peer_left(i); apsession_host_peer_left(i); }
            if (cfg.mode == MODE_HOST && i > 0) {   /* the other guests forget it too (guest_other_left) */
                MsgPeerLeft pl;
                int j;
                pl.type = M_PEERLEFT; pl.player = (uint8_t)i; pl.reason = (uint8_t)ev.code;
                for (j = 1; j < MAX_PEERS; j++) if (j != i && s_peer[j].connected) send_to(j, 1, &pl, sizeof pl);
            }
            if (i == 0) { locks_reset(); events_reset(); grounditems_session_end(); }
            puppet_forget_peer(puppet_slot(i));
            if (cfg.mode == MODE_HOST && i > 0) companions_return_monsters(puppet_slot(i));
            companions_forget_peer(puppet_slot(i));
            monsters_forget_player(i);
            npcs_forget_player(i);
            mp_log("player %d left (reason %d)", i + 1, ev.code);
            if (hud_player_name(i)[0]) hud_toastf("%s left", hud_player_name(i)); else hud_toastf("Player %d left", i + 1);
            hud_player_left(i);
            if (i == 0 && cfg.mode == MODE_GUEST) { s_guestSynced = 0; s_netUp = 0; s_hostLeft = 1;
                {   int j;
                    for (j = 1; j < MAX_PEERS; j++) if (j != s_me && s_peer[j].connected) {   /* the other guests went with the host */
                        puppet_forget_peer(puppet_slot(j)); companions_forget_peer(puppet_slot(j));
                        monsters_forget_player(j); npcs_forget_player(j);
                    }
                    memset(s_peer, 0, sizeof s_peer);
                    latejoin_abandon("the host left");
                    s_rejoinCheck = 0;
                    for (j = 0; j < MAX_PEERS; j++) hud_player_left(j); }
                if (s_worldLoaded) { s_toTitle = 1; mp_log("the host left; back to the title (the world was the host's)"); }
                else mp_log("the host left");
                hud_toast("The host left the session"); }
        } else if (ev.type == NET_EV_MSG && cfg.mode == MODE_GUEST && i == 0 && ev.len > 0 && ev.data[0] == M_JOINSTATE) {
            guest_join_state(ev.data, ev.len);   /* joinapprove: waiting for the host's answer, or refused */
            if (!s_netUp) { net_free(ev.data); break; }
        } else if (ev.type == NET_EV_MSG && cfg.mode == MODE_HOST && joinauth_host_gate(i, ev.data, ev.len, ev.reliable)) {
            ;   /* joinapprove: the password answer, or a guest not let in yet (its messages wait in joinauth.c) */
        } else if (ev.type == NET_EV_MSG && cfg.mode == MODE_HOST && i > 0 && relay_gate(i, &ev)) {
            ;   /* secrelay: over its budget: an unreliable message dropped, a reliable one waits (relay_drain) */
        } else if (ev.type == NET_EV_MSG) {
            s_msgReliable = ev.reliable;
            handle_msg(i, ev.data, ev.len);
        }
        net_free(ev.data);
    }
}

/* Every minute while others share the world: the runs each region sent and applied, and the host's
 * conflicts (DESIGN.md section 5, "Known conflict risks": a region in every line is churn). */
static void log_region_traffic(void)
{
    static uint32_t lastOut[128], lastIn[128], lastConf[128];
    char line[600];
    int i, n = ss_region_count(), pos = 0;
    if (n > 128) n = 128;
    line[0] = 0;
    for (i = 0; i < n; i++) {
        uint32_t o, in, c;
        ss_region_traffic(i, &o, &in, &c);
        if ((o != lastOut[i] || in != lastIn[i] || c != lastConf[i]) && pos < (int)sizeof line - 80)
            pos += snprintf(line + pos, sizeof line - pos, " %s %u/%u", ss_region_name(i), o - lastOut[i], in - lastIn[i]);
        if (c != lastConf[i] && pos < (int)sizeof line - 24)
            pos += snprintf(line + pos, sizeof line - pos, " (%u conflicts)", c - lastConf[i]);
        lastOut[i] = o; lastIn[i] = in; lastConf[i] = c;
    }
    if (pos) mp_log("world traffic, last minute (runs out/in):%s", line);
}

/* Diagnostics: zone-2 game flags (bits 4096.., SetFlagBit / map flag ids) that changed on this PC,
 * sampled every 30 frames while a session runs, with whether a scene runs here; the other PC's log
 * shows the same bit arriving. */
#define RVA_g_gameFlagsBuffer_mp 0xE9E4B0   /* -> {u32 zone2_base, u32 zone2_bits, u8 *bits} */
static void log_zone2_changes(void)
{
    static uint8_t prev[320];
    static int have;
    uint8_t *gb = RF4V(uint8_t *, RVA_g_gameFlagsBuffer_mp), *bits;
    char line[400];
    int k, b, pos = 0;
    if (!gb || !world_ready() || !mp_others_present()) { have = 0; return; }
    __try {
        uint32_t base = *(uint32_t *)gb;
        bits = *(uint8_t **)(gb + 8);
        if (!bits || base != 4096) return;
        bits += 512;
        if (!have) { memcpy(prev, bits, sizeof prev); have = 1; return; }
        for (k = 0; k < (int)sizeof prev && pos < (int)sizeof line - 32; k++) {
            uint8_t d = (uint8_t)(bits[k] ^ prev[k]);
            for (b = 0; d && b < 8; b++) if (d & (1 << b))
                pos += snprintf(line + pos, sizeof line - pos, " %d%s", k * 8 + b, (bits[k] >> b) & 1 ? "+" : "-");
        }
        memcpy(prev, bits, sizeof prev);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
    if (pos) mp_log("map flags changed (%s):%s", RF4V(void *, RVA_g_currentScene) ? "a scene runs here" : "no scene here", line);
}

/* A scene runs on this PC: a cutscene object (g_currentScene) or the scene VM (g_currentSceneContext
 * +8 -> VM, +0x70 state 2..4). talkToo = 0 leaves out a plain villager talk (a primary bank below 48
 * or above 224: villager and second banks; 48..224 are town events and story). */
int mp_local_scene(int talkToo)
{
    uint8_t *vm;
    uint32_t st;
    if (RF4V(void *, RVA_g_currentScene)) return 1;
    vm = *(uint8_t **)((uint8_t *)RF4(0xE3CB10) + 8);
    if (!vm) return 0;
    st = *(uint32_t *)(vm + 0x70);
    if (st < 2 || st > 4) return 0;
    if (!talkToo) {
        uint8_t *slot = *(uint8_t **)(vm + 0x20);
        if (slot && *(int32_t *)(slot + 8) == 1) {
            int32_t bank = *(int32_t *)(slot + 0xC);
            if (bank < 48 || bank > 224) return 0;
        }
    }
    return 1;
}

/* Scene weather stays on the PC whose scene sets it (SetWeather in 121 scenes): while a scene runs
 * here the weather regions are paused (ss_set_region_paused): the host does not send its scene
 * weather, a guest keeps its own scene weather and gets the host's back when the scene ends. */
static void scene_weather_tick(void)
{
    static const char *const names[] = { "weather_pack", "weather_state", "weather_code", "weather_storm", "weather_heavy" };
    static int paused = -1;
    int now = world_ready() && mp_others_present() && mp_local_scene(1), i;
    if (now == paused) return;
    paused = now;
    for (i = 0; i < 5; i++) ss_set_region_paused(ss_region_index(names[i]), now);
    if (now) mp_log("scene here: weather kept local until it ends");
}

static void night_reset(void);

/* Short drops (DESIGN.md section 4): a link that goes quiet stays up for [mp] link_timeout seconds (net.c
 * keeps pinging and resending, and follows the other side to a new address by its token). Meanwhile
 * everything is kept as it is on both sides (the host keeps the guest's player, puppet, locks, claims,
 * tokens and monster presence: they are freed by the disconnect only), and the players are told. When
 * datagrams flow again the reliable channel delivers what was queued, in order; a guest that was cut off
 * for more than LINK_RESYNC_MS also asks for the whole world again (M_LOADED + ML_RESYNC, as an out-of-
 * step world: it stays where it is). Only the timeout ends the session as before. */
#define LINK_QUIET_MS  3000    /* no datagram for this long: the link counts as lost (pings every 250 ms) */
#define LINK_BACK_MS   1000
#define LINK_RESYNC_MS 10000
static DWORD s_quietSince[MAX_PEERS];   /* GetTickCount() when the link to that peer went quiet; 0 = not */
static void link_watch(void)
{
    int i;
    if (!s_netUp) { memset(s_quietSince, 0, sizeof s_quietSince); return; }
    for (i = 0; i < MAX_PEERS; i++) {
        const char *who = hud_player_name(i);
        int q = (cfg.mode == MODE_HOST ? i > 0 : i == 0) && s_peer[i].connected ? net_quiet_ms(i) : -1;
        if (q < 0) { s_quietSince[i] = 0; continue; }
        if (!s_quietSince[i] && q >= LINK_QUIET_MS) {
            s_quietSince[i] = GetTickCount() - (DWORD)q;
            if (!s_quietSince[i]) s_quietSince[i] = 1;
            mp_log("link to player %d quiet for %d ms; keeping the session up to %d s", i + 1, q, cfg.link_timeout);
            if (i == 0) hud_toastf("Connection to the host lost - reconnecting (up to %d s)", cfg.link_timeout);
            else if (who[0]) hud_toastf("%s's connection dropped - waiting up to %d s", who, cfg.link_timeout);
            else hud_toastf("Player %d's connection dropped - waiting up to %d s", i + 1, cfg.link_timeout);
        } else if (s_quietSince[i] && q < LINK_BACK_MS) {
            DWORD lost = GetTickCount() - s_quietSince[i];
            s_quietSince[i] = 0;
            mp_log("link to player %d back after %lu ms", i + 1, (unsigned long)lost);
            if (i == 0) {
                hud_toast("Reconnected to the host");
                if (lost > LINK_RESYNC_MS && s_guestSynced && world_ready()) {   /* a long gap: the whole world again */
                    s_guestSynced = 0;
                    send_resync();
                    mp_log("link back after %lu s: asking the host for a full snapshot", (unsigned long)(lost / 1000));
                }
            } else if (who[0]) hud_toastf("%s is back", who);
            else hud_toastf("Player %d is back", i + 1);
        }
    }
}
static int link_lost_s(int i) { return s_netUp && i >= 0 && i < MAX_PEERS && s_quietSince[i] ? (int)((GetTickCount() - s_quietSince[i]) / 1000) : -1; }

/* Called every frame from the tick hook, before the game's tick. */
static void session_frame(void)
{
    int i, synced = cfg.mode == MODE_HOST ? 0 : s_guestSynced;
    static int wasReady;
    int ready = world_ready();

    rejoin_tick();
    if (cfg.mode == MODE_OFF) return;   /* a join from the title was given up: this PC plays its own saves (late_frame) */
    pump_network();
    if (cfg.mode == MODE_OFF) return;
    if (cfg.mode == MODE_HOST) GUARDED("join approval", joinauth_tick());   /* joinapprove: answers, timeouts */
    link_watch();
    guest_leave_world_tick();
    GUARDED("scene weather", scene_weather_tick());
    if (s_tick % 30 == 0) GUARDED("zone2 log", log_zone2_changes());
    GUARDED("locks", locks_tick());
    GUARDED("events", events_tick());
    GUARDED("scene clock", clock_pause_tick());
    apply_options();
    host_state_tick(0);
    guest_quickjoin_tick();
    GUARDED("world", world_tick());
    GUARDED("mapreveal", mapreveal_tick());   /* mapreveal: rooms the others explore, drawn on this minimap */
    if (cfg.mode == MODE_HOST) host_morning();
    if (cfg.mode == MODE_HOST) GUARDED("savenag", savenag_frame(s_netUp && ready));   /* netsave: save reminder */
    if (ready != wasReady) {
        wasReady = ready;
        if (!ready) {   /* back at the title (or reloading) */
            upload_last_self();
            puppet_world_unloading(); bodysfx_world_unloading(); monsters_world_unloading(); companions_world_unloading(); npcs_world_unloading();
            locks_reset(); events_reset(); grounditems_reset();
            ss_reset(); world_reset(); mapreveal_reset();
            night_reset();
            /* host: the guests' characters belong to the world just left (saved with it or lost with
             * it); kept, the next world's send_full handed them out as "newer than your sidecar" */
            if (cfg.mode == MODE_HOST) memset(s_known, 0, sizeof s_known);
            s_guestSynced = 0;
            for (i = 0; i < MAX_PEERS; i++) s_peer[i].synced = 0;
        } else {
            s_arrivedAt = s_tick;
            s_haveLastSelf = 0;   /* a copy of the last world's never goes into this one */
            ss_reset(); world_reset(); mapreveal_reset();
        }
        if (cfg.mode == MODE_GUEST) {
            MsgLoaded m = { M_LOADED, (int16_t)(ready ? s_curSlotFile : -1) };
            send_to(0, 1, &m, sizeof m);
        }
    }
    if (cfg.mode == MODE_HOST) for (i = 1; i < MAX_PEERS; i++) { host_check_sync(i); synced |= s_peer[i].synced; }
    if (cfg.mode == MODE_GUEST && ready && !s_selfApplied && s_tick - s_arrivedAt > 300) guest_apply_self_now();   /* host never synced us */

    /* my player state, every frame */
    if (ready) {
        struct { MsgPlayer m; BodySfxBlock x; } pm;   /* bodysfx: sounds and lure after the state (older builds ignore them) */
        MsgPlayer *m = &pm.m;
        int len;
        memset(&pm, 0, sizeof pm);
        m->type = M_PLAYER;
        m->from = (uint8_t)s_me;
        m->flags = (uint8_t)(s_myFlags | PF_IN_WORLD);
        m->slotFile = (int16_t)s_curSlotFile;
        puppet_capture(&m->st);
        len = (int)sizeof(MsgPlayer) + bodysfx_capture(&pm.x);
        if (cfg.mode == MODE_HOST) { for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 0, &pm, len); }
        else if (s_guestSynced) send_to(0, 0, &pm, len);
    }
    if (ready && s_tick % COMP_SEND_EVERY == 0) {   /* my companions and mount */
        MsgCompanions mc;
        int n = companions_capture(&mc);
        if (n > 0) {
            mc.type = M_COMPANIONS; mc.from = (uint8_t)s_me;
            if (cfg.mode == MODE_HOST) { for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 0, &mc, n); }
            else if (s_guestSynced) send_to(0, 0, &mc, n);
        }
    }
    GUARDED("puppet", puppet_tick());
    GUARDED("bodysfx", bodysfx_tick());
    GUARDED("companions", companions_tick());
    GUARDED("pvp", pvp_frame());
    GUARDED("monsters", monsters_tick());
    GUARDED("spell effects", companions_effects_tick());
    GUARDED("monspawn", monspawn_tick());
    GUARDED("npcs", npcs_tick());
    GUARDED("barnsync", barnsync_tick());
    GUARDED("requests", requests_tick());   /* lefts-economy: overspent purse notice */
    GUARDED("grounditems", grounditems_tick(0));
    GUARDED("chests", chests_tick());
    if (cfg.mode == MODE_HOST) GUARDED("sharedfiles", sharedfiles_host_tick());
    GUARDED("emotes", emotes_tick());
    {   /* maze places (monsters.c) */
        MsgPlace pm;
        int k;
        for (k = 0; k < 4 && monsters_place_poll(&pm); k++) {
            pm.type = M_PLACE; pm.from = (uint8_t)s_me;
            if (cfg.mode == MODE_HOST) { for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 1, &pm, sizeof pm); }
            else send_to(0, 1, &pm, sizeof pm);
        }
    }
    GUARDED("hud frame", hud_frame());

    /* shared world deltas */
    if (ready && synced && !s_inNight && s_tick % (uint32_t)cfg.sync_every == 0) {
        if (cfg.mode == MODE_HOST) {
            for (i = 1; i < MAX_PEERS; i++) {
                int n;
                if (!s_peer[i].synced) continue;
                s_scratch[0] = M_DELTA;
                n = ss_collect_for_peer(i - 1, s_scratch + 1, SCRATCH_BYTES - 1);
                if (n > 0) send_to(i, 1, s_scratch, n + 1);
            }
        } else {
            int n;
            s_scratch[0] = M_DELTA;
            n = ss_collect(s_scratch + 1, SCRATCH_BYTES - 1);
            if (n > 0) send_to(0, 1, s_scratch, n + 1);
            if (ss_need_full()) {   /* data was dropped or a block moved: ask for the whole world again */
                s_guestSynced = 0;
                send_resync();
                mp_log("world out of step; asking the host for a full snapshot");
            }
            GUARDED("desync", desync_after_collect());   /* a due check follows its last delta (syncguard) */
        }
    }
    GUARDED("desync", desync_tick());
    if (ready && s_tick % 600 == 0) upload_self(0);
    if (ready) GUARDED("cache self", cache_self());
    if (s_tick % 600 == 0) guest_settings_writeback();
    if (ready && synced && s_tick % 3600 == 1800) log_region_traffic();
}

/* ------------------------------------------------------------------ nights (sleep.c) */

void mp_set_in_bed(int on)
{
    if (on) {
        if (!(s_myFlags & PF_IN_BED) || !s_bedArmed) { s_bedArmed = 1; s_bedNight = s_night; }
        s_myFlags |= PF_IN_BED;
    } else if (!s_inNight) { s_myFlags &= (uint8_t)~PF_IN_BED; s_bedArmed = 0; }
}

/* sleep.c (task scenegate): this PC's night is not over yet -- on a guest, the host's morning has not been
 * applied (s_inNight stays up until its M_FULL); a scene's sleep holds the scene until then */
int mp_night_pending(void) { return s_inNight; }

/* May this PC's bed start the night now?
 * Host: with "sleep together", once every guest sharing the world waits in bed; otherwise at once.
 * Guest: when the host's night has started (its PF_NIGHT stays up until the morning is sent). */
int mp_all_in_bed(void)
{
    int i;
    if (!(s_myFlags & PF_IN_BED)) return 0;
    if (cfg.mode == MODE_GUEST) return s_guestSynced && (s_peer[0].flags & (PF_BED_GO | PF_NIGHT));   /* the host's go, or its night */
    if (!options_get(OPT_SLEEP_TOGETHER)) return 1;
    for (i = 1; i < MAX_PEERS; i++)
        if (s_peer[i].synced && !(s_peer[i].flags & (PF_IN_BED | PF_NIGHT))) return 0;
    return 1;
}

/* sleep.c, host: every player is in bed and the host's bed lets go now. The go goes out in the
 * player state at once, so the guests' beds start together with the host's, not after its fade. */
void mp_bed_go(void)
{
    if (cfg.mode == MODE_GUEST || !mp_others_present()) return;
    s_myFlags |= PF_BED_GO;
}

int mp_others_present(void)
{
    int i;
    if (cfg.mode == MODE_GUEST) return s_guestSynced;
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) return 1;
    return 0;
}

/* The night, in order:
 *  1. the host's bed waits until the guests are in bed (mp_all_in_bed);
 *  2. the host runs its night and keeps PF_NIGHT up, holding the morning back;
 *  3. each guest in bed sees PF_NIGHT, runs its own night (PF_NIGHT up until the morning arrives)
 *     and holds back any world update;
 *  4. once every guest that was in bed reports PF_NIGHT (or after 30 s), the host sends the morning
 *     as a full snapshot; it replaces whatever the guests' own nights computed.
 * Deltas stop meanwhile. A night only a guest sleeps (a story sleep) is undone by fetching the host's
 * world again; the host's own story sleep is the world's night like any other. */
static int s_loneNight;
static int s_morningPending;          /* host: night done, morning not sent yet */
static uint32_t s_morningSince;
static uint8_t s_inBedAtNight;        /* host: guests (bit = player index) that were in bed */
#define MORNING_WAIT_MAX 1800         /* host: frames the morning waits for the guests that were in bed */

/* The world went away (title, a host that left, Shift+F10 then the title): a night or morning still
 * pending belongs to it. Left set, a guest kept s_inNight (every later M_DELTA dropped, PF_IN_BED stuck
 * in its player state) and an M_FULL held for the old world would be applied to the next one. */
static void night_reset(void)
{
    struct Held *h = s_held, *n;
    for (; h; h = n) { n = h->next; free(h->msg); free(h); }
    s_held = NULL; s_heldTail = &s_held;
    if (s_inNight || s_morningPending || s_loneNight) mp_log("world unloaded: the night in progress was dropped");
    s_inNight = s_nightDoneLocal = s_loneNight = s_morningPending = 0;
    s_loneResync = 0;
    s_inBedAtNight = 0;
    s_myFlags &= (uint8_t)~(PF_IN_BED | PF_NIGHT | PF_BED_GO);
    s_bedArmed = 0;
}

/* sleep.c (daybugs): no bed op has run here for a while and this PC is not waiting in bed. PF_IN_BED (and a guest's
 * PF_NIGHT) stayed up after every night that was not this PC's shared night -- a lone night, a morning that came
 * while it was not in its night -- and the host's mp_all_in_bed then counted that player as in bed from then on:
 * the host's next bed started the night at once, without waiting for anyone ("sleep does not wait for the
 * others"), and the awake guest was handed the next morning. */
void mp_bed_idle(void)
{
    uint8_t clear = (uint8_t)(PF_IN_BED | (cfg.mode == MODE_GUEST ? PF_NIGHT : PF_BED_GO));
    if (s_inNight || s_loneNight || !(s_myFlags & clear)) return;
    if (cfg.mode == MODE_HOST && s_morningPending) return;
    s_myFlags &= (uint8_t)~clear;   /* the host's PF_BED_GO too: left up without a night, every guest bed slept at once */
    s_bedArmed = 0;
    mp_log("bed flags cleared (no bed and no night here)");
}

/* sleep.c (daybugs), guest: the host's morning came while this player was in bed (its bed wait or bed sequence
 * began before that morning): this player's night has passed already. Its own night would start from that
 * morning (Player_SleepInBed +0x1EF6E0 moves a clock at 6:00 or later to the next day) and wake it a day later
 * than everyone else: Spring 9 -> 11. */
int mp_bed_night_passed(void)
{
    return sleep_night_passed(cfg.mode == MODE_GUEST, s_bedArmed, s_bedNight, s_night, s_inNight);
}

void mp_night_begin(void)
{
    int i;
    if (!mp_others_present()) return;
    if (cfg.mode == MODE_GUEST && s_guestSynced && world_ready() && !s_inNight) {
        /* sceneresults: what changed since the last collect goes out before the night (a night of its
         * own replaces this PC's world, and a lone night's results are never sent). daybugs: not while a night
         * already runs here: the world then holds that night's results (the next morning's date), which reached
         * the host as "a guest's later day" and moved the world a day ahead of its own night */
        int n;
        s_scratch[0] = M_DELTA;
        n = ss_collect(s_scratch + 1, SCRATCH_BYTES - 1);
        if (n > 0) send_to(0, 1, s_scratch, n + 1);
    }
    if (cfg.mode == MODE_GUEST && !mp_all_in_bed()) { s_loneNight = 1; mp_log("a night only you slept; the host's world is fetched again afterwards"); return; }
    s_inNight = 1;
    s_nightDoneLocal = 0;
    s_myFlags |= PF_NIGHT;
    if (cfg.mode == MODE_HOST) {
        s_inBedAtNight = 0;
        for (i = 1; i < MAX_PEERS; i++)
            if (s_peer[i].synced && (s_peer[i].flags & (PF_IN_BED | PF_NIGHT))) s_inBedAtNight |= (uint8_t)(1 << i);
    }
    mp_log("night %u begins", s_night + 1);
}

void mp_night_end(void)
{
    if (s_loneNight) {
        s_loneNight = 0;
        /* sceneresults: the night's own results (the next morning, the rested villagers) are agreed here and
         * never sent; what the scene changes after it (a story sleep's AdvanceStoryProgress at its end) is
         * kept over the host's full and sent then */
        ss_rebaseline();
        s_loneResync = 1;
        s_guestSynced = 0;
        send_resync();
        return;
    }
    if (cfg.mode == MODE_HOST && !s_inNight && mp_others_present()) {   /* the host's own story sleep */
        s_inNight = 1;
        s_inBedAtNight = 0;
        s_myFlags |= PF_NIGHT;
    }
    if (!s_inNight) return;
    if (cfg.mode == MODE_HOST) {
        s_morningPending = 1;
        s_morningSince = s_tick;
        mp_log("night done here; the morning goes out once the guests in bed have slept");
    } else {
        s_nightDoneLocal = 1;   /* the host's morning replaces ours when it arrives */
        mp_log("night done here; waiting for the host's morning");
        release_held();
    }
}

/* world.c: the host's own day changed during play (staying up past 6:00, a scripted time skip, a
 * guest's later clock): everyone gets the new day in full. */
void mp_host_day_advanced(void)
{
    int i;
    if (cfg.mode != MODE_HOST || s_inNight || s_morningPending || !world_ready()) return;
    ss_rebaseline();
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_full(i);
    mp_log("the host's new day was sent to everyone");
}

/* Host, every frame: send the morning when the guests that were in bed have run their nights. */
static void host_morning(void)
{
    int i, ready = 1;
    if (!s_morningPending) return;
    for (i = 1; i < MAX_PEERS; i++)
        if ((s_inBedAtNight >> i & 1) && s_peer[i].synced && !(s_peer[i].flags & PF_NIGHT)) ready = 0;
    /* daybugs: 30 s, was 10 s. A guest's bed sequence (the spouse walking to the bed, the fade) on a slow PC took
     * longer: the morning came first, that guest's night then began on the new morning and woke it a day later */
    if (!ready && s_tick - s_morningSince < MORNING_WAIT_MAX) return;
    s_morningPending = 0;
    s_night++;
    s_inNight = 0;
    s_myFlags &= (uint8_t)~(PF_IN_BED | PF_NIGHT | PF_BED_GO);
    {   /* sceneresults: the awake guests' changes from the night, against their snapshots from before it */
        int held = ss_deferred_count(), n;
        s_applyingHeld = 1;
        n = held ? ss_apply_deferred() : 0;
        s_applyingHeld = 0;
        if (held) mp_log("night %u: %d of %d world update(s) received during the night applied", s_night, n, held);
    }
    ss_rebaseline();   /* the new morning is the baseline; each guest gets it in full */
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_full(i);
    mp_log("night %u: the morning was sent to everyone%s", s_night, ready ? "" : " (some guests did not sleep in time)");
}

/* desync.c (syncguard): no night, lone night, morning or resync after a lone night in progress, so the agreed
 * copies are comparable (deltas stop or are held meanwhile and a full snapshot follows) */
int mp_sync_settled(void) { return !s_inNight && !s_loneNight && !s_loneResync && !s_morningPending; }

/* ------------------------------------------------------------------ shared state for feature files (patch.h) */

int      mp_session_running(void) { return mp_others_present(); }
int      mp_is_host(void)         { return cfg.mode != MODE_GUEST; }
uint32_t mp_tick(void)            { return s_tick; }

/* Shared monsters: mp_map_authority() is the lowest-index rule monsters.c starts from; monsters.c
 * makes authority sticky (whoever streams a room keeps it) and hands it over on leave or pause.
 * Another player counts as on my map when its state is fresh, it is in the field, and its room and
 * maze place key are mine. */
static int peer_on_my_map(int i)
{
    if (i == s_me || i < 0 || i >= MAX_PEERS || !s_peer[i].lastState) return 0;
    if (GetTickCount() - s_peer[i].lastState > 2000 || !(s_peer[i].flags & PF_IN_WORLD)) return 0;
    if (cfg.mode == MODE_HOST ? !s_peer[i].synced : !s_guestSynced) return 0;
    return s_peer[i].room == RF4V(uint16_t, RVA_g_currentRoomId) && s_peer[i].place == monsters_place_key();
}

/* events.c (festival lobby, host): the room player i is in, -1 when unknown (not in the world, stale, not synced) */
int mp_player_room(int i)
{
    if (i == s_me) return world_ready() && !(RF4V(uint32_t, RVA_g_globalGameStateFlags) & 0x401000u) ? (int)RF4V(uint16_t, RVA_g_currentRoomId) : -1;
    if (i < 0 || i >= MAX_PEERS || !s_peer[i].lastState) return -1;
    if (GetTickCount() - s_peer[i].lastState > 2000 || !(s_peer[i].flags & PF_IN_WORLD)) return -1;
    if (cfg.mode == MODE_HOST ? !s_peer[i].synced : !s_guestSynced) return -1;
    return s_peer[i].room;
}

int mp_map_authority(void)
{
    int i;
    if (getenv("RF4MP_MON_FORCE_MIRROR")) { for (i = 0; i < MAX_PEERS; i++) if (peer_on_my_map(i)) return 0; }   /* test: the bot plays the authority */
    for (i = 0; i < s_me; i++) if (peer_on_my_map(i)) return 0;
    return 1;
}

int mp_player_index(void) { return s_me; }
int mp_world_ready(void) { return world_ready(); }
int mp_players_on_my_map(void);
int mp_map_others(void) { return mp_players_on_my_map(); }

/* monsters.c: to every other player on my map (a guest goes through the host, which relays). */
/* npcs.c: a guest sends to the host; the host sends to every synced guest (reliable) */
void mp_npc_send_all(const void *msg, int len)
{
    int i;
    if (cfg.mode == MODE_GUEST) { if (s_guestSynced) send_to(0, 1, msg, len); return; }
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) send_to(i, 1, msg, len);
}

void mp_monster_send(int reliable, const void *msg, int len)
{
    int i;
    uint16_t room = len >= 6 ? *(const uint16_t *)((const uint8_t *)msg + 4) : 0;   /* MonMsgHdr room */
    if (cfg.mode == MODE_GUEST) { send_to(0, reliable, msg, len); return; }
    /* to the guests on the room the message is about (a "bye" for the room just left goes there) */
    for (i = 1; i < MAX_PEERS; i++)
        if (s_peer[i].synced && s_peer[i].room == room && GetTickCount() - s_peer[i].lastState < 2000) send_to(i, reliable, msg, len);
}

int mp_players_on_my_map(void)
{
    int i, n = 0;
    for (i = 0; i < MAX_PEERS; i++) n += peer_on_my_map(i);
    return n;
}

/* overlay.cpp: hooks an RF4S.exe import, and reads the session for its panel */
void *mp_hook_import(const char *dll, const char *func, void *dest) { return hook_import(dll, func, dest); }

/* Returns 1 on a guest (session options are read-only there). */
int mp_status(char *buf, int n)
{
    const char *m = cfg.mode == MODE_HOST ? "Hosting" : cfg.mode == MODE_GUEST ? "Guest" : "Local test";
    if (cfg.mode == MODE_OFF && s_lateJoin) {   /* the boot join failed: own saves until a join from the title */
        if (s_rejoinState) snprintf(buf, n, "Guest - joining %s:%d ... - build %s", cfg.host, cfg.port, version_label());
        else snprintf(buf, n, "Guest - not joined (%s): you play your own saves; Join (at the title) tries again - build %s",
                      s_joinFailed[0] ? s_joinFailed : "not connected", version_label());
        return 1;
    }
    if (cfg.mode == MODE_GUEST)
        snprintf(buf, n, "%s - player %d, %s - build %s", m, s_me + 1, !s_netUp ? "not connected" : s_guestSynced ? "in the host's world" : "connected, not in the world yet", version_label());
    else
        snprintf(buf, n, "%s on UDP %d - %s - build %s", m, cfg.port, mp_others_present() ? "players in the world" : "nobody else in the world yet", version_label());
    return cfg.mode == MODE_GUEST;
}

/* The HUD's status line (lower left): what the session is doing right now, in a few words.
 * Returns 0 when there is nothing to say (solo play). */
int mp_status_short(char *buf, int n)
{
    const char *host = hud_player_name(0)[0] ? hud_player_name(0) : "the host";
    int i, slot = -1, joining = -1, players = 0, ping = 0;
    if ((cfg.mode == MODE_GUEST || s_lateJoin) && s_rejoinState) { snprintf(buf, n, "Joining %s:%d ...", cfg.host, cfg.port); return 1; }
    if (cfg.mode == MODE_OFF && s_lateJoin) {   /* the boot join failed: this PC plays its own saves */
        if (s_worldLoaded) snprintf(buf, n, "Not joined (%s) - your own game; join from the title", s_joinFailed[0] ? s_joinFailed : "not connected");
        else if (cfg.join_retry && !s_lateSolo && !s_lateRefused) snprintf(buf, n, "Not joined (%s) - trying again every %d s; Shift+F10 joins now", s_joinFailed[0] ? s_joinFailed : "not connected", cfg.join_retry);
        else snprintf(buf, n, "Not joined (%s) - Shift+F10 joins %s", s_joinFailed[0] ? s_joinFailed : "not connected", cfg.host);
        return 1;
    }
    if (cfg.mode == MODE_GUEST && !s_netUp && guest_plays_host_world() && !s_worldLoaded) {   /* left, at the title: it can join again */
        if (s_joinFailed[0]) snprintf(buf, n, "Could not join (%s) - Shift+F10 tries again", s_joinFailed);
        else snprintf(buf, n, "%s - Shift+F10 joins %s again", s_hostLeft ? "The host left" : "You left the session", cfg.host);
        return 1;
    }
    if (s_joinFailed[0]) { snprintf(buf, n, "Could not join (%s) - playing alone", s_joinFailed); return 1; }
    if (cfg.mode == MODE_GUEST) {
        if (s_hostLeft) { snprintf(buf, n, "The host left - disconnected"); return 1; }
        if (!s_netUp) return 0;
        if (s_rejoinCheck & RJ_FILESDL) { snprintf(buf, n, "Downloading %s's shared files for the next start (%d left) ...", host, sharedfiles_guest_pending()); return 1; }
        if (s_rejoinCheck) { snprintf(buf, n, "Connected - checking %s's files ...", host); return 1; }
        if (link_lost_s(0) >= 0) { snprintf(buf, n, "Connection to %s lost - reconnecting (%d of %d s)", host, link_lost_s(0), cfg.link_timeout); return 1; }
        if (s_guestSynced) { snprintf(buf, n, "In %s's world - ping %d ms", host, net_rtt_ms(0)); return 1; }
        if (s_worldLoaded) { snprintf(buf, n, "Joining %s's world ...", host); return 1; }
        switch (mp_quickjoin_state(&slot)) {
        case QJ_HOST_AT_TITLE: snprintf(buf, n, "Connected - waiting for %s to load a game", host); break;
        case QJ_HOST_UNSAVED:  snprintf(buf, n, "Connected - waiting for %s to save its new game", host); break;
        case QJ_FETCHING:      snprintf(buf, n, "Downloading %s's save ...", host); break;
        case QJ_READY:         snprintf(buf, n, "Ready - Story Mode joins %s's world (file %d)", host, slot); break;
        default:               snprintf(buf, n, "Connected to %s", host); break;
        }
        return 1;
    }
    if (cfg.mode != MODE_HOST) return 0;
    if (!s_netUp) { snprintf(buf, n, "Not hosting - UDP port %d could not be opened", cfg.port); return 1; }
    for (i = 1; i < MAX_PEERS; i++) {
        if (!s_peer[i].connected) continue;
        if (link_lost_s(i) >= 0) {   /* a short drop: kept until the link timeout */
            if (hud_player_name(i)[0]) snprintf(buf, n, "%s: connection lost - waiting (%d of %d s)", hud_player_name(i), link_lost_s(i), cfg.link_timeout);
            else snprintf(buf, n, "Player %d: connection lost - waiting (%d of %d s)", i + 1, link_lost_s(i), cfg.link_timeout);
            return 1;
        }
        if (!s_peer[i].synced) { if (joining < 0) joining = i; continue; }
        players++;
        if (net_rtt_ms(i) > ping) ping = net_rtt_ms(i);
    }
    if (joining >= 0) {
        if (hud_player_name(joining)[0]) snprintf(buf, n, "%s is joining ...", hud_player_name(joining));
        else snprintf(buf, n, "Player %d is joining ...", joining + 1);
    } else if (players)
        snprintf(buf, n, "Hosting - %d other player%s - ping %d ms", players, players > 1 ? "s" : "", ping);
    else
        snprintf(buf, n, "Hosting on UDP port %d - waiting for players", cfg.port);
    return 1;
}

/* F9 panel (host): the address to give the guests, and what to forward by hand if the router refused */
int mp_join_line(char *buf, int n) { if (cfg.mode != MODE_HOST || !s_netUp) return 0; upnp_join_address(buf, n); return 1; }
int mp_hint_line(char *buf, int n) { return cfg.mode == MODE_HOST && s_netUp && upnp_hint(buf, n); }
int mp_forward_line(char *buf, int n) { if (cfg.mode != MODE_HOST || !s_netUp) return 0; upnp_status(buf, n); return 1; }

int mp_player_row(int i, char *buf, int n)
{
    if (i < 0 || i >= MAX_PEERS || i == s_me || !s_peer[i].connected) return 0;
    if (cfg.mode == MODE_GUEST && i != 0) {   /* another guest (relayed): no link of ours to measure */
        int in = s_guestSynced && s_peer[i].lastState && GetTickCount() - s_peer[i].lastState < 2000 && (s_peer[i].flags & PF_IN_WORLD);
        snprintf(buf, n, "Player %d: %s%s", i + 1, in ? "in the world" : "not in the world", (s_peer[i].flags & PF_IN_BED) && in ? ", in bed" : "");
        return 1;
    }
    if (link_lost_s(i) >= 0) {
        snprintf(buf, n, "Player %d%s: connection lost - waiting (%d of %d s)", i + 1, i == 0 ? " (host)" : "", link_lost_s(i), cfg.link_timeout);
        return 1;
    }
    snprintf(buf, n, "Player %d%s: %s, ping %d ms%s", i + 1, i == 0 ? " (host)" : "",
             (cfg.mode == MODE_HOST ? s_peer[i].synced : s_guestSynced) ? "in the world" : "joining",
             s_netUp ? net_rtt_ms(i) : -1, (s_peer[i].flags & PF_IN_BED) ? ", in bed" : "");
    return 1;
}

/* ------------------------------------------------------------------ local test mode */

/* One game: my own state comes back as a puppet 30 frames late and 32 units to the right
 * (puppet_local_echo). Region deltas are collected (and only logged). */
static void local_frame(void)
{
    static int wasReady;
    int ready = world_ready();
    if (ready && !wasReady && getenv("RF4MP_TEST_SWAP_GENDER")) {   /* test: put my own character back as the other gender */
        static GuestPayload g;
        if (capture_self(&g)) { g.is_frey = !g.is_frey; apply_self(&g); }
    }
    if (ready != wasReady) { wasReady = ready; if (!ready) { puppet_world_unloading(); bodysfx_world_unloading(); monsters_world_unloading(); companions_world_unloading(); } ss_reset(); world_reset(); events_reset(); locks_reset(); grounditems_reset(); }
    if (ready && s_tick % (uint32_t)cfg.sync_every == 0) {
        int n = ss_collect(s_scratch, SCRATCH_BYTES);
        if (n > 0 && getenv("RF4MP_TRACE")) mp_log("frame %u: local world changes: %d bytes", s_tick, n);
    }
    apply_options();
    GUARDED("locks", locks_tick());
    GUARDED("events", events_tick());
    if (ready && options_get(OPT_SHOW_PLAYERS)) puppet_local_echo(30, 32 << 12);
    else if (ready) puppet_forget_peer(1);   /* show_players off: despawn the echo (puppet_world_unloading only unlinks it, leaving it standing) */
    else { puppet_world_unloading(); bodysfx_world_unloading(); }   /* not monsters_world_unloading: it ran every frame here and dropped every mirror */
    companions_local_echo(ready && options_get(OPT_SHOW_PLAYERS), 30, 32 << 12);
    bodysfx_local_echo(ready && options_get(OPT_SHOW_PLAYERS), 32 << 12);
    GUARDED("puppet", puppet_tick());
    GUARDED("bodysfx", bodysfx_tick());
    GUARDED("companions", companions_tick());
    {   /* friendly fire on the echo: my hits on it come back to me */
        PvpHit h;
        PvpResult r;
        pvp_tick();
        while (pvp_take_outgoing(&h)) pvp_apply_incoming(&h, h.victim);
        PvpNumbers nb;
        while (pvp_take_result(&r)) pvp_show_result(1, &r);
        while (pvp_take_numbers(&nb)) {}   /* my own numbers: the game showed them here */
        { MsgPartyHeal hm; while (companions_take_heal(&hm)) companions_apply_heal(1, &hm.h); }   /* partyheal: my heals of the echo come back to me */
        pvp_local_echo_attacks(ready && options_get(OPT_SHOW_PLAYERS), 30, 32 << 12);   /* and its swings hit me */
    }
    monsters_local_echo(getenv("RF4MP_MON_ECHO") != NULL, 48 << 12);
    GUARDED("monsters", monsters_tick());
    GUARDED("spell effects", companions_effects_tick());
    GUARDED("grounditems", grounditems_tick(ready && getenv("RF4MP_GI_ECHO") != NULL));   /* shared ground items with an echo copy */
    if (ready && options_get(OPT_SHOW_PLAYERS)) {   /* the echo gets a name and vitals like a real player */
        static int named;
        if (!named) { hud_set_player(1, 1, "Echo"); hud_toast("Local test: your echo is Player 2"); named = 1; }
        if (s_tick % 30 == 0) { HudVitals v; if (hud_capture_vitals(&v)) hud_set_vitals(1, &v); }
    }
}

/* Leave the session (Shift+F10, F9 "Reconnect"): every other player goes as on a disconnect; a guest goes
 * back to the title. */
static int      s_autoRejoin;           /* F9 "Reconnect" on a guest: join again once back at the title */
static uint32_t s_autoRejoinAt;
static void leave_session(const char *why)
{
    mp_log("%s: leaving the session", why);
    upload_and_drain();   /* a guest's character up to the moment it leaves */
    net_shutdown();
    s_netUp = 0;
    /* the world keeps running here: every other player goes as on a disconnect. The *_world_unloading
     * calls only forget bodies the game's teardown is about to destroy; in a running world they left
     * the puppets, companion puppets and monster mirrors standing frozen for good. */
    {
        int j;
        for (j = 0; j < MAX_PEERS; j++) {
            if (j == s_me) continue;
            if (cfg.mode == MODE_HOST) companions_return_monsters(puppet_slot(j));   /* the barn monsters a guest had out */
            puppet_forget_peer(puppet_slot(j));
            companions_forget_peer(puppet_slot(j));
            monsters_forget_player(j);   /* their mirrors adopt here at once */
            npcs_forget_player(j);
        }
    }
    puppet_world_unloading(); bodysfx_world_unloading(); companions_world_unloading();   /* nothing left to forget; resets their state */
    locks_reset(); events_reset(); grounditems_session_end();
    {   int j; for (j = 0; j < MAX_PEERS; j++) hud_player_left(j); }
    hud_toast("You left the session");
    memset(s_peer, 0, sizeof s_peer);
    latejoin_abandon("you left");
    s_rejoinCheck = 0;
    s_guestSynced = 0;
    set_title("Rune Factory 4 Special");
    /* a guest's world is the host's (its copy cannot be saved here): back to the title, as when the
     * host leaves (guest_leave_world_tick). The host keeps playing its own world solo. */
    if (cfg.mode == MODE_GUEST && s_worldLoaded) { s_toTitle = 1; mp_log("%s on a guest: back to the title (the world was the host's)", why); }
}

/* F9 panel (overlay.cpp). Guest only. Resync: the host sends the whole world again, the guest stays in it
 * (M_LOADED + ML_RESYNC, as when the world is out of step). Reconnect: leave, back to the title, join again
 * (rejoin_start); at the title it joins at once. */
/* 1 = Reconnect (a guest of a host's world), 2 = Join (the boot join failed: at the title only) */
int mp_reconnect_available(void)
{
    if (cfg.mode == MODE_OFF && s_lateJoin) return 2;
    return cfg.mode == MODE_GUEST && guest_plays_host_world();
}
int mp_resync_available(void) { return cfg.mode == MODE_GUEST && s_netUp && s_guestSynced && s_worldLoaded; }
void mp_resync_now(void)
{
    if (!mp_resync_available()) return;
    s_guestSynced = 0;
    send_resync();
    mp_log("F9 Resync or a desync check: asking the host for a full snapshot");
    hud_toast("Asking the host for the whole world again");
}
void mp_reconnect_now(void)
{
    if (!mp_reconnect_available()) return;
    if (cfg.mode == MODE_OFF) {   /* the boot join failed: join from the title */
        if (latejoin_possible()) rejoin_start(0);
        else if (!s_rejoinState) hud_toast(s_worldLoaded ? "Go back to the title to join the host" : "Joining starts at the title");
        return;
    }
    if (rejoin_possible()) { rejoin_start(0); return; }
    s_autoRejoin = 1;
    s_autoRejoinAt = s_tick;
    if (s_netUp) leave_session("F9 Reconnect");
    else hud_toast("Reconnecting once back at the title");
}

/* ------------------------------------------------------------------ fault reports */

/* Everything that switches itself off reports here (DESIGN.md section 3, "Fault guards"): GUARDED, the
 * modules' own __try guards (mp_fault_filter, fault.h), the startup checks (mp_fault_disabled, and the
 * install's log lines through fault_capture). The book is fault_logic.h. A report is one log line
 * (module, feature, exception code, address as module+RVA, map), an amber toast for this player and a
 * line in the F9 panel's Session tab; a fault is also told to the other players as an M_CHAT line that
 * starts with FL_WIRE_MARK (the host relays it like any chat line). Filters only log and write the book;
 * toasts and messages go out from fault_frame_end, on the game thread, after the frame. */
static FlBook           s_faults;
static CRITICAL_SECTION s_faultLock;   /* the game thread, the panel's draw and (startup) mp_init */
static int              s_guardEntry[32];   /* k_guard slot -> book index + 1 (0 = never faulted) */
static int              s_guardLost[32];    /* the book was full: that slot stays off */

/* GUARDED's subsystems. restart: FL_MAP = its per-frame call keeps no state a fault could leave half
 * done (restarts after the next map change); FL_WORLD = the world-left resets in session_frame /
 * local_frame (locks_reset, events_reset, world_reset, the *_world_unloading calls, grounditems_reset)
 * or the module's own not-in-world path rebuild all of it (restarts once the world is left: title or
 * reload); FL_NEVER = no reset path for its state. */
static const struct { const char *name, *feature; uint8_t restart; } k_guard[] = {
    { "scene weather", "scene weather",                         FL_MAP },     /* recomputed every frame */
    { "zone2 log",     "the map flag log",                      FL_MAP },     /* diagnostics; re-primes when no world */
    { "locks",         "container locks",                       FL_WORLD },   /* locks_reset */
    { "events",        "shared story and town events",          FL_WORLD },   /* events_reset */
    { "world",         "the shared world refresh",              FL_WORLD },   /* world_reset */
    { "puppet",        "the other players' characters",         FL_WORLD },   /* puppet_world_unloading */
    { "bodysfx",       "the other players' sounds and lure",    FL_WORLD },   /* bodysfx_world_unloading */
    { "companions",    "companions and mounts",                 FL_WORLD },   /* companions_world_unloading */
    { "pvp",           "friendly fire",                         FL_NEVER },   /* no reset: hit queue, grab state */
    { "monsters",      "shared monsters",                       FL_WORLD },   /* monsters_world_unloading */
    { "monspawn",      "scene-spawned monsters",                FL_WORLD },   /* monspawn_world_unloading (from monsters) */
    { "npcs",          "shared villagers",                      FL_WORLD },   /* npcs_world_unloading (session only) */
    { "barnsync",      "barn monsters",                         FL_WORLD },   /* its tick: orphan_all + stream_reset */
    { "requests",      "overspent purse notices",               FL_MAP },     /* two counters, re-sampled */
    { "grounditems",   "ground items",                          FL_WORLD },   /* grounditems_reset */
    { "chests",        "chests and crates",                     FL_WORLD },   /* its tick: carry_reset; hooks keep the rest */
    { "sharedfiles",   "sending the shared files",              FL_MAP },     /* a send queue */
    { "apsession",     "the Archipelago session's patches",     FL_NEVER },   /* a fault mid-apply leaves its records unsure */
    { "emotes",        "emotes",                                FL_MAP },     /* 3-second timers */
    { "hud",           "the HUD (messages, name tags)",         FL_MAP },     /* timers and lookups */
    { "hud frame",     "sending your name and vitals",          FL_MAP },     /* re-sent every 5 s anyway */
    { "cache self",    "the last copy of your character",       FL_MAP },     /* a copy taken again */
    { "charmodel",     "character models",                      FL_WORLD },   /* its tick: a rebuilt player resets it */
    { "desync",        "the world sync checks",                 FL_WORLD },   /* its state is rebuilt on the next full */
    { "other",         "a multiplayer feature",                 FL_NEVER },   /* a name missing above */
};
#define GUARD_N ((int)(sizeof k_guard / sizeof k_guard[0]))

static void fault_lock(void)   { EnterCriticalSection(&s_faultLock); }
static void fault_unlock(void) { LeaveCriticalSection(&s_faultLock); }

static int guard_slot(const char *name)
{
    int k;
    for (k = 0; k < GUARD_N - 1; k++) if (!strcmp(k_guard[k].name, name)) return k;
    mp_log("fault guard: \"%s\" is not in k_guard; it never restarts", name);
    return GUARD_N - 1;
}

static int guard_off(int slot)
{
    int i = s_guardEntry[slot] - 1;
    return s_guardLost[slot] || (i >= 0 && s_faults.e[i].off);
}

/* RF4MP_FORCE_FAULT=name[:seconds]: a write through NULL inside that guard (code C0000005 in rf4mpdriver.dll) */
static int          s_forceSlot = -2, s_forceMs;
static DWORD        s_forceStart;
static int *volatile s_forceNull;
static void guard_force(int slot)
{
    if (s_forceSlot == -2) {
        const char *v = getenv("RF4MP_FORCE_FAULT");
        char name[32];
        const char *colon;
        int k;
        s_forceSlot = -1;
        if (!v || !*v) return;
        colon = strrchr(v, ':');
        fl_copy(name, sizeof name, v);
        if (colon && colon - v < (int)sizeof name) name[colon - v] = 0;
        s_forceMs = (colon ? atoi(colon + 1) : 30) * 1000;
        if (s_forceMs < 0) s_forceMs = 0;
        for (k = 0; k < GUARD_N - 1; k++) if (!_stricmp(k_guard[k].name, name)) s_forceSlot = k;
        mp_log(s_forceSlot >= 0 ? "RF4MP_FORCE_FAULT: %s faults %d s after it starts in a world (test)"
                                : "RF4MP_FORCE_FAULT: no guarded subsystem \"%s\"", name, s_forceMs / 1000);
    }
    if (slot != s_forceSlot || !world_ready()) return;
    if (!s_forceStart) s_forceStart = GetTickCount() | 1;
    if (GetTickCount() - s_forceStart < (DWORD)s_forceMs) return;
    s_forceStart = 0;   /* re-armed by the next run after a restart */
    mp_log("RF4MP_FORCE_FAULT: faulting %s now (test)", k_guard[slot].name);
    *s_forceNull = 1;
}

/* "RF4S.exe+1A2B3C" / "rf4mpdriver.dll+1234" */
static void fault_where(const void *addr, char *buf, int n)
{
    HMODULE m = NULL;
    char mod[MAX_PATH] = "?";
    const char *b;
    if (addr && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &m))
        GetModuleFileNameA(m, mod, sizeof mod);
    b = strrchr(mod, '\\') ? strrchr(mod, '\\') + 1 : mod;
    if (m) snprintf(buf, n, "%s+%llX", b, (unsigned long long)((uintptr_t)addr - (uintptr_t)m));
    else snprintf(buf, n, "%p (no module)", addr);
}

static int fault_report_ex(const char *module, const char *feature, int restart, unsigned long code, const void *addr,
                           const unsigned long long *access, const char *detail)
{
    char where[96], why[FL_WHY], acc[40] = "";
    int i, isNew, room = world_ready() ? (int)RF4V(uint16_t, RVA_g_currentRoomId) : -1;
    FlEntry e;
    fault_where(addr, where, sizeof where);
    if (access) snprintf(acc, sizeof acc, " (access %llX)", *access);
    if (room >= 0) snprintf(why, sizeof why, "code %08lX at %s, map %d", code, where, room);
    else snprintf(why, sizeof why, "code %08lX at %s, not in a world", code, where);
    fault_lock();
    i = fl_note(&s_faults, -1, module, feature, FLK_FAULT, restart, why, &isNew);
    if (i >= 0) e = s_faults.e[i]; else memset(&e, 0, sizeof e);
    fault_unlock();
    mp_log("FAULT in %s (%s): %s%s, frame %u; %s; %s (fault %d, restarts used %d of %d). Please send this log.",
           module, feature, why, acc, s_tick, detail ? detail : "switched off",
           i >= 0 ? fl_next_step(&e) : "stays off (the fault list is full)", (int)e.faults, (int)e.retries, FL_RETRIES);
    return i;
}

static int guard_filter(EXCEPTION_POINTERS *ep, int slot)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    unsigned long long acc = r->NumberParameters > 1 ? (unsigned long long)r->ExceptionInformation[1] : 0ull;
    int i = fault_report_ex(k_guard[slot].name, k_guard[slot].feature, k_guard[slot].restart, r->ExceptionCode,
                            r->ExceptionAddress, &acc, "switched off");
    if (i >= 0) s_guardEntry[slot] = i + 1;
    else s_guardLost[slot] = 1;
    return EXCEPTION_EXECUTE_HANDLER;
}

int mp_fault_filter(struct _EXCEPTION_POINTERS *ep, const char *module, const char *feature, const char *detail)
{
    EXCEPTION_RECORD *r = ep->ExceptionRecord;
    unsigned long long acc = r->NumberParameters > 1 ? (unsigned long long)r->ExceptionInformation[1] : 0ull;
    fault_report_ex(module, feature, FL_NEVER, r->ExceptionCode, r->ExceptionAddress, &acc, detail);
    return EXCEPTION_EXECUTE_HANDLER;
}

void mp_fault_report(const char *module, const char *feature, unsigned long code, const void *addr, const char *detail)
{
    fault_report_ex(module, feature, FL_NEVER, code, addr, NULL, detail);
}

void mp_fault_disabled(const char *module, const char *feature, const char *why)
{
    int isNew;
    char line[FL_WHY];
    snprintf(line, sizeof line, "%s: %s", module, why);
    fault_lock();
    fl_note(&s_faults, -1, module, feature, FLK_STARTUP, FL_NEVER, line, &isNew);
    fault_unlock();
    if (isNew) mp_log("DISABLED %s (%s): %s", feature, module, why);
}

/* mp_init's install: a line saying something is off ("unexpected bytes", "not hooked", ...) is listed as
 * a startup disable. "module: why; what is off" -> module, feature = what is off. The raw hook_call /
 * patch_bytes lines are left out (the module's own line after them says what it means). */
static void fault_capture(const char *line)
{
    static const char *const pat[] = { "unexpected", "not as expected", "does not match", "differs", "not hooked",
                                       "not wrapped", "hook failed", "hooks failed", "not found", "not placed",
                                       "unavailable", "disabled", "incomplete", ": only ", "NOT locked" };
    char module[FL_MODULE] = "session", feature[FL_FEATURE];
    const char *c, *rest = line, *semi;
    int k, hit = 0;
    if (!strncmp(line, "hook ", 5) || !strncmp(line, "patch", 5)) return;
    for (k = 0; k < (int)(sizeof pat / sizeof pat[0]) && !hit; k++) hit = strstr(line, pat[k]) != NULL;
    if (!hit) return;
    c = strstr(line, ": ");
    if (c && c - line < FL_MODULE && !memchr(line, ';', c - line)) {
        memcpy(module, line, c - line);
        module[c - line] = 0;
        rest = c + 2;
    }
    semi = strrchr(rest, ';');
    fl_copy(feature, sizeof feature, semi ? semi + 1 + (semi[1] == ' ') : rest);
    fault_lock();
    fl_note(&s_faults, -1, module, feature, FLK_STARTUP, FL_NEVER, line, NULL);
    fault_unlock();
}

/* mp_init: an install's summary line, listed only when that module listed nothing itself */
static void install_failed(const char *module, const char *what)
{
    int had;
    s_installCapture = 0;
    mp_log("%s", what);
    s_installCapture = 1;
    fault_lock();
    had = fl_find_module(&s_faults, -1, module) >= 0;
    if (!had) fl_note(&s_faults, -1, module, what, FLK_STARTUP, FL_NEVER, what, NULL);
    fault_unlock();
}

static int fault_startup_count(void)
{
    int i, n = 0;
    fault_lock();
    for (i = 0; i < s_faults.n; i++) n += s_faults.e[i].player < 0 && s_faults.e[i].kind == FLK_STARTUP;
    fault_unlock();
    return n;
}

/* the fault report to the other players: an M_CHAT line (host: to every synced guest; guest: to the host,
 * which relays it). 1 = sent to someone. */
static int fault_send(const char *text, int len)
{
    uint8_t m[3 + CHAT_TEXT_BYTES];
    int i, n = 0;
    if (!s_netUp || (cfg.mode != MODE_HOST && cfg.mode != MODE_GUEST) || len <= 0) return 0;
    if (len > CHAT_TEXT_BYTES - 1) len = CHAT_TEXT_BYTES - 1;
    m[0] = M_CHAT; m[1] = (uint8_t)s_me; m[2] = (uint8_t)len;
    memcpy(m + 3, text, len);
    if (cfg.mode == MODE_GUEST) { if (!s_guestSynced) return 0; send_to(0, 1, m, 3 + len); return 1; }
    for (i = 1; i < MAX_PEERS; i++) if (s_peer[i].synced) { send_to(i, 1, m, 3 + len); n++; }
    return n > 0;
}

static void fault_on_remote(int from, const char *text, int len)
{
    char module[FL_MODULE], feature[FL_FEATURE], sentence[CHAT_TEXT_BYTES], line[CHAT_TEXT_BYTES + 16];
    int off, changed;
    if (from < 0 || from >= MAX_PEERS || !fl_unwire(text, len, &off, module, sizeof module, feature, sizeof feature, sentence, sizeof sentence)) return;
    fault_lock();
    fl_remote(&s_faults, from, module, feature, off, &changed);
    fault_unlock();
    mp_log("player %d reports: %s (%s)", from + 1, sentence, module);
    if (!changed) return;
    if (off) hud_warnf("Player %d: %s", from + 1, sentence);
    else hud_toastf("Player %d: %s", from + 1, sentence);
    snprintf(line, sizeof line, "[mod] %s", sentence);
    chat_on_message(from, line, (int)strlen(line));   /* also in the chat log, so it stays readable */
}

/* After every frame (tick_hook): a map change or a world left restarts what may restart; toasts and
 * reports for what changed; the startup list once a world is reached. */
static void fault_frame_end(void)
{
    static int wasReady, lastRoom = -1, startupShown;
    int ready = world_ready(), room = ready ? (int)RF4V(uint16_t, RVA_g_currentRoomId) : -1, ev = 0, i, k;
    struct { char feature[FL_FEATURE], module[FL_MODULE]; int off, retries, restart, toast, tell; } todo[8];
    int nTodo = 0;
    if (wasReady && !ready) ev = FLE_WORLD;
    else if (wasReady && ready && room != lastRoom) ev = FLE_MAP;
    wasReady = ready;
    lastRoom = room;
    fault_lock();
    if (ev)
        for (i = 0; i < s_faults.n; i++)
            if (fl_restart_due(&s_faults, i, ev)) {
                fl_restarted(&s_faults, i);
                for (k = 0; k < GUARD_N; k++) if (s_guardEntry[k] == i + 1 && k == s_forceSlot) s_forceStart = 0;
                mp_log("fault guard: %s (%s) runs again after the %s (restart %d of %d)", s_faults.e[i].feature, s_faults.e[i].module,
                       ev == FLE_MAP ? "map change" : "world was left", s_faults.e[i].retries, FL_RETRIES);
            }
    for (i = 0; i < s_faults.n; i++) {   /* another player who left: its reports go with it */
        FlEntry *e = &s_faults.e[i];
        if (e->player >= 0 && e->off && (e->player == s_me || !s_peer[e->player].connected)) e->off = 0;
    }
    for (i = 0; i < s_faults.n && nTodo < 8; i++) {
        FlEntry *e = &s_faults.e[i];
        int show = fl_show_due(e), tell = fl_tell_due(e);
        if (!show && !tell) continue;
        fl_copy(todo[nTodo].feature, FL_FEATURE, e->feature);
        fl_copy(todo[nTodo].module, FL_MODULE, e->module);
        todo[nTodo].off = e->off; todo[nTodo].retries = e->retries; todo[nTodo].restart = e->restart;
        todo[nTodo].toast = show; todo[nTodo].tell = tell;
        if (show) e->shown = (uint8_t)(e->off ? 1 : 2);
        nTodo++;
    }
    fault_unlock();
    for (k = 0; k < nTodo; k++) {
        char sentence[200], wire[CHAT_TEXT_BYTES];
        FlEntry tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.player = -1; tmp.kind = FLK_FAULT; tmp.off = (uint8_t)todo[k].off; tmp.retries = (uint8_t)todo[k].retries;
        tmp.restart = (uint8_t)todo[k].restart;
        if (todo[k].off) snprintf(sentence, sizeof sentence, "%s stopped working (an error); %s. Please send the logs.", todo[k].feature, fl_next_step(&tmp));
        else snprintf(sentence, sizeof sentence, "%s works again (restart %d of %d).", todo[k].feature, todo[k].retries, FL_RETRIES);
        if (todo[k].toast) {
            if (todo[k].off) hud_warnf("Multiplayer: %s", sentence);
            else hud_toastf("Multiplayer: %s", sentence);
        }
        if (todo[k].tell) {
            int n = fl_wire(wire, sizeof wire, todo[k].off, todo[k].module, todo[k].feature, sentence);
            if (fault_send(wire, n)) {
                fault_lock();
                i = fl_find(&s_faults, -1, todo[k].module, todo[k].feature);
                if (i >= 0) s_faults.e[i].told = (uint8_t)(todo[k].off ? 1 : 2);
                fault_unlock();
            } else if (!todo[k].off) {   /* nobody heard "off": "running again" needs no telling */
                fault_lock();
                i = fl_find(&s_faults, -1, todo[k].module, todo[k].feature);
                if (i >= 0 && !s_faults.e[i].told) s_faults.e[i].told = 2;
                fault_unlock();
            }
        }
    }
    if (ready && !startupShown) {
        int n = fault_startup_count();
        startupShown = 1;
        if (n) hud_warnf("Multiplayer: %d feature%s off on this PC (unexpected game code). F9 > Session lists them; please send the logs.",
                         n, n == 1 ? " is" : "s are");
    }
}

/* F9 panel, Session tab */
int mp_fault_header(char *buf, int n)
{
    int i, any = 0;
    fault_lock();
    for (i = 0; i < s_faults.n && !any; i++) any = s_faults.e[i].player < 0 || s_faults.e[i].off;
    fault_unlock();
    if (!any) return 0;
    snprintf(buf, n, "Something in the mod stopped working. Please send the logs (%s in the game folder, and the other players' too).",
             s_logName[0] ? s_logName : "rf4mp\\logs");
    return 1;
}

int mp_fault_count(void) { return s_faults.n; }

int mp_fault_line(int i, char *buf, int n)
{
    FlEntry e;
    if (i < 0 || n <= 0) return 0;
    fault_lock();
    if (i >= s_faults.n) { fault_unlock(); return 0; }
    e = s_faults.e[i];
    fault_unlock();
    if (!fl_line(&e, buf, n)) return 0;
    return e.off ? 2 : 1;
}

/* ------------------------------------------------------------------ the tick hook */

static InputTickFn s_origInputTick;

static void blank_pad(void)   /* the panel or the chat box has the keyboard: the game sees no input */
{
    uint8_t *pad = (uint8_t *)RF4(RVA_PadBlock);
    memset(pad, 0, 0x0C);          /* released / pressed / held edges */
    memset(pad + 0x28, 0, 4);      /* high bits */
    memset(pad + 0x38, 0, 0x14);   /* key bits, analog bits, sticks */
}

/* The mode off after a failed boot join (s_lateJoin): this PC plays its own saves and nothing of the
 * session runs, only the ways to join from the title: Shift+F10, the F9 panel (opened at the title only;
 * its Join button) and an automatic try every [mp] join_retry seconds while the title is up, until a game
 * of this PC's own is loaded (the player chose to play alone then; Shift+F10 at the title still joins).
 * rejoin_tick takes the connect's result and turns the mode to guest (DESIGN.md section 3, "Joining later"). */
static void late_frame(void)
{
    static int f9, f10, told;
    int title = !s_worldLoaded && quickjoin_at_title(), k;
    if (overlay_wants_input()) blank_pad();
    GUARDED("pad", pad_tick(title || overlay_is_open(), 0));   /* controller: the panel as F9 here, no emotes */
    if (title && !told) {   /* once, at the first title: why this is solo play, and how to join */
        told = 1;
        hud_toastf("Could not join the host (%s): you play your own saves. Shift+F10 or F9 joins from the title", s_joinFailed[0] ? s_joinFailed : "not connected");
    }
    k = key_down(VK_F9) != 0;
    if (k && !f9 && (title || overlay_is_open())) overlay_toggle();
    f9 = k;
    if (s_worldLoaded) {
        if (!s_lateSolo) mp_log("joining from the title: a game of this PC's own was loaded; no more automatic tries (Shift+F10 at the title joins)");
        s_lateSolo = 1;
        if (overlay_is_open()) overlay_toggle();
    }
    k = key_down(VK_F10) && key_down(VK_SHIFT);
    if (k && !f10) {
        if (latejoin_possible()) rejoin_start(0);
        else if (!s_rejoinState) hud_toast(s_worldLoaded ? "Go back to the title to join the host (Shift+F10 there)" : "Joining starts at the title");
    }
    f10 = k;
    if (cfg.join_retry && !s_lateSolo && !s_lateRefused && latejoin_possible() && s_tick - s_lateTry >= (uint32_t)cfg.join_retry * 60) rejoin_start(1);
    rejoin_tick();
    s_tick++;
}

static void __fastcall tick_hook(void *block)
{
    static int firstFrame = 1;
    s_origInputTick(block);
    if (block) return;   /* explicit-block calls are not the frame poll */
    stats_frame(s_netUp);     /* session stats (stats.c): before the summary, which writes its stat.* lines */
    sessrep_frame(s_netUp);   /* the session summary (sessrep.c): every mode, also a late join's title */
    GUARDED("apsession", apsession_tick(cfg.mode == MODE_HOST, s_netUp && (cfg.mode == MODE_HOST || s_peer[0].connected), !s_rejoinCheck));
    if (cfg.mode == MODE_OFF) { if (s_lateJoin) late_frame(); return; }
    if (overlay_wants_input()) blank_pad();
    GUARDED("pad", pad_tick(1, 1));   /* controller combos, the emote wheel (pad.cpp) */
    if (firstFrame) {
        firstFrame = 0;
        if (cfg.mode == MODE_HOST) {
            s_netUp = net_host((uint16_t)cfg.port, accept_guest);
            mp_log(s_netUp ? "hosting on UDP %d" : "could not open UDP %d; playing solo", cfg.port);
            if (s_netUp) set_title("Rune Factory 4 Special - hosting");
            if (s_netUp) upnp_start((uint16_t)cfg.port, cfg.upnp, mp_log);
        }
    }
    track_arrival();
    GUARDED("hud", hud_tick());
    GUARDED("charmodel", charmodel_tick());
    {
        static int f9;
        int k = key_down(VK_F9) != 0;
        if (k && !f9) overlay_toggle();
        f9 = k;
    }
    if (cfg.mode == MODE_LOCAL) local_frame();
    else session_frame();
    sleep_tick();
    {   /* Shift+F10 in a session leaves it; pressed again at a guest's title it joins again */
        static int wasKey;
        int key = key_down(VK_F10) && key_down(VK_SHIFT);
        if (key && !wasKey && !s_netUp && cfg.mode == MODE_GUEST) {
            if (rejoin_possible()) rejoin_start(0);
            else if (!s_rejoinState && guest_plays_host_world()) hud_toast("Back at the title, Shift+F10 joins the host again");
        }
        wasKey = key;
    }
    if (s_netUp && key_down(VK_F10) && key_down(VK_SHIFT)) leave_session("Shift+F10");
    if (s_autoRejoin && cfg.mode == MODE_GUEST) {   /* F9 "Reconnect": join again once back at the title */
        if (rejoin_possible()) { s_autoRejoin = 0; rejoin_start(0); }
        else if (s_tick - s_autoRejoinAt > 60 * 60) { s_autoRejoin = 0; mp_log("reconnect: the title was not reached within a minute; press Shift+F10 at the title"); }
    }
    if (s_tick % 3600 == 0)
        mp_log("frame %u: world %d arrived %d field %d gsf %08X slot %d synced %d", s_tick, (int)s_worldLoaded,
               s_arrived, in_field(), RF4V(uint32_t, RVA_g_globalGameStateFlags), s_curSlotFile, mp_others_present());
    fault_frame_end();
    s_tick++;
}

/* ------------------------------------------------------------------ init */

/* Thunk on the title boot task's init: mov rax,&s_worldLoaded; mov dword [rax],0; mov rax,orig; jmp rax */
static int hook_title_boot(void)
{
    uint8_t *site = g_base + RVA_TitleBootInitLea, *t;
    int32_t disp;
    static const uint8_t lea_rdx[] = { 0x48, 0x8D, 0x15 };
    if (memcmp(site, lea_rdx, 3) || site + 7 + *(int32_t *)(site + 3) != g_base + RVA_Boot_TitleMode) {
        mp_log("title boot hook: unexpected bytes at +%X", RVA_TitleBootInitLea);
        return 0;
    }
    if (!(t = exec_alloc(32))) return 0;
    t[0] = 0x48; t[1] = 0xB8; *(uint64_t *)(t + 2) = (uint64_t)&s_worldLoaded;
    t[10] = 0xC7; t[11] = 0x00; *(uint32_t *)(t + 12) = 0;
    t[16] = 0x48; t[17] = 0xB8; *(uint64_t *)(t + 18) = (uint64_t)(g_base + RVA_Boot_TitleMode);
    t[26] = 0xFF; t[27] = 0xE0;
    disp = (int32_t)(t - (site + 7));
    write_code(site + 3, &disp, 4);
    return 1;
}

void mp_init(void)
{
    IMAGE_NT_HEADERS *nt;
    char *slash;
    g_base = (uint8_t *)GetModuleHandleA(NULL);
    InitializeCriticalSection(&s_logLock);
    InitializeCriticalSection(&s_faultLock);
    GetModuleFileNameA(NULL, s_dir, sizeof s_dir);
    if ((slash = strrchr(s_dir, '\\'))) *slash = 0;
    load_config();
    {
        char path[MAX_PATH];
        const char *role = cfg.mode == MODE_HOST ? "host" : cfg.mode == MODE_GUEST ? s_guestSub : cfg.mode == MODE_LOCAL ? "local" : "solo";
        char logs[MAX_PATH];
        snprintf(logs, sizeof logs, "%s\\rf4mp", s_dir);  CreateDirectoryA(logs, NULL);
        snprintf(logs, sizeof logs, "%s\\rf4mp\\logs", s_dir);  CreateDirectoryA(logs, NULL);
        snprintf(path, sizeof path, "%s\\rf4mp_%s.log", logs, role);
        keep_old_logs(logs, path, role);
        s_log = fopen(path, "w");
        snprintf(s_logName, sizeof s_logName, "rf4mp\\logs\\rf4mp_%s.log", role);
        snprintf(path, sizeof path, "%s\\rf4mp.ini", s_dir);
        version_init(path, NULL);
        mp_log("rf4mp build %s (id %016llX, %s)%s", version_label(), (unsigned long long)version_id(), version_source(),
               version_ignore() ? "; ignore_version on: a different mod build may join" : "");
        crashdump_init(s_dir, role);   /* crash reports in rf4mp\crashes (crashdump.c, DESIGN.md section 16b) */
        sessrep_init(s_dir, role);     /* session summaries in rf4mp\logs (sessrep.c, DESIGN.md section 16b) */
        fixes_apply(path);
        options_load(path, cfg.mode == MODE_GUEST);
        savenag_init(path);   /* netsave: the host's save reminder setting ([options] save_reminder*) */
        hud_init(path, cfg.mode == MODE_GUEST);
        if (cfg.mode == MODE_GUEST) hud_apply_local_name(hud_local_name());
    }
    if (cfg.mode == MODE_OFF) { mp_log("multiplayer off"); return; }
    nt = (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew);
    s_exeStamp = nt->FileHeader.TimeDateStamp;
    s_exeSize = nt->OptionalHeader.SizeOfImage;
    s_me = 0;
    s_scratch = (uint8_t *)malloc(SCRATCH_BYTES);
    net_init(mp_log);
    net_set_timeout(cfg.link_timeout * 1000);   /* a short drop keeps the session (link_watch) */
    ss_init(cfg.mode != MODE_GUEST, g_base, NULL, 0, ss_ready, NULL);
    ss_set_write_hook(write_hook, NULL);
    if (cfg.mode == MODE_HOST || cfg.mode == MODE_GUEST) {   /* desync checks (syncguard): [mp] desync_every= */
        char ini[MAX_PATH];
        snprintf(ini, sizeof ini, "%s\\rf4mp.ini", s_dir);
        desync_init(ini, cfg.mode == MODE_GUEST);
        joinauth_init(ini, cfg.mode == MODE_HOST, host_admit, host_replay);   /* joinapprove: [mp] password, ask_join */
        if (cfg.mode == MODE_GUEST) {   /* the host's rejoin ticket for this guest game (its own folder) */
            snprintf(ini, sizeof ini, "%s\\rf4mp", s_dir); CreateDirectoryA(ini, NULL);
            snprintf(ini, sizeof ini, "%s\\rf4mp\\%s", s_dir, s_guestSub); CreateDirectoryA(ini, NULL);
            snprintf(ini, sizeof ini, "%s\\rf4mp\\%s\\join_ticket.bin", s_dir, s_guestSub);
            joinauth_guest_ticket_file(ini);
        }
        {   /* netcrypt (net.c, DESIGN.md section 4 Encryption): rf4mp\host_key.bin / known_hosts, and the
             * session password in the handshake's keys */
            uint8_t pw[128];
            int n = joinauth_password(pw, sizeof pw);
            snprintf(ini, sizeof ini, "%s\\rf4mp", s_dir);
            CreateDirectoryA(ini, NULL);
            net_set_key_dir(ini);
            net_set_password(pw, n);
            SecureZeroMemory(pw, sizeof pw);
        }
    }
    if (cfg.mode == MODE_GUEST && cfg.guest_slot > 1) mp_log("guest number %d on this PC (own identity, rf4mp\\%s, its own log)", cfg.guest_slot, s_guestSub);
    mp_log("rf4mp loaded: mode %s, exe %08X/%u", cfg.mode == MODE_HOST ? "host" : cfg.mode == MODE_GUEST ? "guest" : "local",
           s_exeStamp, s_exeSize);

    s_origInputTick = (InputTickFn)RF4(RVA_Input_TickPadStickPointerAndMotion);
    if (!s_scratch || !hook_call(RVA_TickCallSite, RVA_Input_TickPadStickPointerAndMotion, (void *)tick_hook)) {
        mp_log("tick hook failed (unknown RF4S.exe version?); multiplayer disabled");
        cfg.mode = MODE_OFF;
        return;
    }
    s_installCapture = 1;   /* until "hooks installed": what the install says is off is listed (fault_capture) */
    if (!storage_install()) mp_log("the guest may load its own saves (save folder hooks incomplete)");
    sharedfiles_set_guest_subdir(s_guestSub);
    sharedfiles_init(s_dir, cfg.share_folders, cfg.mode == MODE_GUEST);
    sharedfiles_set_backlog(share_backlog);   /* secnet: the host's file sends wait for the link */
    if (cfg.mode == MODE_GUEST) sharedfiles_install();
    apsession_init(s_dir, cfg.mode == MODE_HOST, cfg.mode == MODE_GUEST);
    {
        static const uint32_t sites[] = { RVA_ApplySite_BootMainWorld, RVA_ApplySite_LoadDataBuild,
                                          RVA_ApplySite_TitleCharSelect };
        int i, ok = 0;
        for (i = 0; i < 3; i++) ok += hook_call(sites[i], RVA_rf3BackupLoadDataApply, (void *)load_apply_hook);
        if (ok != 3) mp_log("save-apply hooks: only %d/3", ok);
    }
    if (!hook_call(RVA_NewGameInitCallSite, RVA_Game_NewGame_InitWorldData, (void *)new_game_hook))
        mp_log("new-game hook failed; a host's new game is not seen as a world until it is loaded");
    if (!hook_title_boot()) mp_log("title boot hook failed; a return to title may not be noticed");
    if (!hook_call(RVA_LoadJustInitCallSite, RVA_rf3BackupLoadJustInit, (void *)load_just_init_hook)
        || !hook_call(RVA_ContinueJustInitCallSite, RVA_rf3BackupContinueJustInit, (void *)continue_just_init_hook)
        || !hook_call(RVA_SaveInitCallSite, RVA_rf3BackupSaveInit, (void *)save_init_hook))
        mp_log("sidecar hooks failed; guest progress will not be saved");
    if (!hook_call(RVA_SaveSysCallSite, RVA_rf3BackupSaveInit, (void *)sys_save_hook))
        mp_log("system-save hook failed; a guest's save menu would write the replica's rf4_sys.sav");
    if (!hook_call(RVA_ShipSite_HourTick, RVA_ShippingBin_ProcessOvernight, (void *)shipping_hook)
        || !hook_call(RVA_ShipSite_Sleep, RVA_ShippingBin_ProcessOvernight, (void *)shipping_sleep_hook))
        mp_log("shipping hooks failed; a guest's PC would add shipping income again");
    world_install();
    mapreveal_install();   /* mapreveal: after ss_init (it looks up its region) */
    if (cfg.mode == MODE_GUEST && !quickjoin_install()) mp_log("quick join unavailable: Story Mode opens its submenu as usual");
    if (cfg.mode == MODE_GUEST) {   /* the host's rf3.mc, text and em.bin at boot */
        char gd[MAX_PATH];
        snprintf(gd, sizeof gd, "%s\\rf4mp\\%s", s_dir, s_guestSub);
        scriptsync_install(gd);
    }
    overlay_install();
    locks_install();
    events_install();
    {
        int pvpOk = pvp_install();
        if (!pvpOk) install_failed("pvp", "friendly fire unavailable (unexpected code bytes)");
        monsters_install(M_MONSTER, pvpOk);
    }
    if (!puppet_install()) install_failed("puppet", "puppets disabled (unexpected code bytes)");
    if (!companions_install()) install_failed("companions", "companion puppets disabled (unexpected code bytes)");
    if (!bodysfx_install()) install_failed("bodysfx", "the other players' sounds and lure are off (unexpected code bytes)");
    if (!npcs_install(M_NPC)) install_failed("npcs", "villager sync disabled (unexpected code bytes)");
    barnsync_install();
    if (!grounditems_install()) install_failed("ground items", "shared ground items disabled");
    chests_install();
    requests_install();
    stats_install();   /* session stats (stats.c): its own game hooks */
    charmodel_install();
    sleep_install();
    noescape_install();   /* noescape: the host's "Disable Escape" (noescape.c) */
    s_installCapture = 0;
    mp_log("hooks installed (thunk memory %d of %d bytes used)%s", s_thunkUsed, THUNK_POOL,
           fault_startup_count() ? "; some features are off (listed in the F9 panel's Session tab)" : "");
}

/* The game is closing (the window's X, Alt+F4: SDL_QUIT through overlay.cpp's SDL_PollEvent hook, or
 * WM_CLOSE): leave the session now, on the game thread. From DllMain's process detach (mp_shutdown) the
 * goodbye did not reach anyone: by then every other thread is gone and Winsock is shutting down, so the
 * others only noticed after 30 s of silence (a guest stayed in the host's world, 2026-10-21). A guest's
 * character goes to the host first, and the reliable queue gets up to 1 s to drain. */
/* a guest's character to the host, and up to 1 s for the reliable queue (before net_shutdown) */
static void upload_and_drain(void)
{
    upload_self(1);
    if (cfg.mode == MODE_GUEST && s_peer[0].connected) {
        DWORD start = GetTickCount();
        NetStats st;
        while (GetTickCount() - start < 1000 && net_stats(0, &st) && (st.queuedBytes || st.inFlight)) Sleep(5);
    }
    sharedfiles_session_end();
}

void mp_on_quit(void)
{
    if (!s_netUp) return;
    mp_log("the game is closing: leaving the session");
    sessrep_end("the game is closing");
    upload_and_drain();
    net_shutdown();
    s_netUp = 0;
}

void mp_shutdown(void)
{
    apsession_shutdown();   /* a guest's game without the host's Archipelago patches */
    upnp_stop();
    guest_settings_writeback();
    sessrep_end("the mod unloaded (the game closed)");
    if (s_netUp) { upload_self(1); net_shutdown(); }
    if (s_log) { mp_log("unloaded"); fclose(s_log); s_log = NULL; }
}
