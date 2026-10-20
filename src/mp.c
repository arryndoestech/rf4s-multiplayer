/* RF4S online multiplayer: deterministic input lockstep from the first frame.
 *
 * The guest's game is a replica of the host's: at startup it receives the host's save folder (its
 * storage path is redirected to a copy), both games start the lockstep on their first frame with
 * the same RNG seed, and from then on both run the same simulation from the same inputs. The host
 * drives the title menus and the host's player; the guest drives a second player body.
 * See DESIGN.md. Every RF4S.exe address lives in rf4s.h and is documented in DESIGN.md section 8. */
#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "rf4s.h"
#include "patch.h"

#pragma comment(lib, "ws2_32.lib")

uint8_t *g_base;

/* ------------------------------------------------------------------ log / config */

static FILE *s_log;
static char  s_dir[MAX_PATH];

void mp_log(const char *fmt, ...)
{
    va_list ap;
    if (!s_log) return;
    fprintf(s_log, "[%6lu] ", (unsigned long)(GetTickCount() % 1000000));
    va_start(ap, fmt);
    vfprintf(s_log, fmt, ap);
    va_end(ap);
    fputc('\n', s_log);
    fflush(s_log);
}

enum { MODE_OFF, MODE_HOST, MODE_GUEST };

static struct {
    int  mode;
    char host[128];
    int  port;
    int  delay;        /* input delay in ticks */
    int  spawn_guest;  /* spawn the guest body in the field */
    int  lobby_secs;   /* host: how long the first frame waits for a guest (0 = until F10) */
    char storage[MAX_PATH];  /* optional: use this folder instead of %APPDATA% (testing on copies) */
} cfg;

/* RF4MP_<KEY> environment variables override the ini, so two instances can share one folder. */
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

static void load_config(void)
{
    char ini[MAX_PATH], buf[64];
    snprintf(ini, sizeof ini, "%s\\rf4mp.ini", s_dir);
    cfg_str("mode", "off", buf, sizeof buf, ini);
    cfg.mode = !_stricmp(buf, "host") ? MODE_HOST : !_stricmp(buf, "guest") ? MODE_GUEST : MODE_OFF;
    cfg_str("host", "127.0.0.1", cfg.host, sizeof cfg.host, ini);
    cfg.port        = cfg_int("port", 47774, ini);
    cfg.delay       = cfg_int("input_delay", 3, ini);
    cfg.spawn_guest = cfg_int("spawn_guest_body", 1, ini);
    cfg.lobby_secs  = cfg_int("lobby_seconds", 0, ini);
    cfg_str("storage", "", cfg.storage, sizeof cfg.storage, ini);
    if (cfg.delay < 1) cfg.delay = 1;
    if (cfg.delay > 15) cfg.delay = 15;
}

/* ------------------------------------------------------------------ hooking */

/* Allocate an executable page within +-2 GB of the image so a rel32 call can reach it. */
static uint8_t *alloc_near(uint8_t *target)
{
    SYSTEM_INFO si;
    uintptr_t addr, lo;
    GetSystemInfo(&si);
    addr = ((uintptr_t)target & ~(uintptr_t)0xFFFF) - 0x10000;
    lo = (uintptr_t)target > 0x70000000 ? (uintptr_t)target - 0x70000000 : 0x10000;
    for (; addr > lo; addr -= si.dwAllocationGranularity) {
        void *p = VirtualAlloc((void *)addr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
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
    if (s_thunkUsed + size > 4096) return NULL;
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

static void write_code(uint8_t *site, const void *bytes, int n)
{
    DWORD old;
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

/* ------------------------------------------------------------------ net protocol */

#define MAGIC      0x4D344652u   /* 'RF4M' */
#define PROTO      2
#define RING       256
#define MAX_REDUND 6

enum { PK_HELLO = 1, PK_WELCOME, PK_READY, PK_INPUT, PK_BYE, PK_XFER, PK_XFERSTAT, PK_PING, PK_VIDEOEND };
enum { S_IDLE, S_CONNECTING, S_CONNECTED, S_RUNNING };

#pragma pack(push, 1)
typedef struct { uint32_t magic; uint8_t type; } PkHdr;
typedef struct { PkHdr h; uint32_t proto, exeStamp, exeSize; } PkHello;
typedef struct { PkHdr h; uint32_t proto; uint8_t accepted; uint64_t seed; uint32_t delay; } PkWelcome;
typedef struct { PkHdr h; uint32_t total, off; uint16_t len; } PkXfer;          /* + len bytes */
typedef struct { PkHdr h; uint32_t have, firstMissing; uint8_t done; } PkXferStat;
typedef struct { PkHdr h; uint32_t ackTick, hashTick; uint64_t hash; uint32_t firstTick; uint8_t count; } PkInput;
typedef struct { PkHdr h; uint32_t seq; } PkVideoEnd;
#pragma pack(pop)

static SOCKET      s_sock = INVALID_SOCKET;
static SOCKADDR_IN s_peer;
static int         s_havePeer;
static volatile int s_state;
static int         s_me;               /* 0 host, 1 guest */
static uint32_t    s_exeStamp, s_exeSize;
static DWORD       s_lastHello;
static volatile DWORD s_lastHeard;     /* last packet from the peer (any type, incl. keep-alive) */
static volatile LONG  s_netStop;
static uint64_t    s_seed;             /* RNG seed both games start the session with */
static int         s_peerReady;
/* movies: Cutscene_PlayVideoById runs its own modal loop (no ticks). Both games enter it on the same
 * tick; it ends in real time or on a skip. Movies are numbered per session; when either side's movie
 * ends, the other side's same movie is skipped, so neither player waits through the rest. */
static uint32_t    s_videoSeq;         /* movies started this session */
static int         s_inVideo;
static volatile uint32_t s_peerVideoEnded;   /* highest movie number the peer has finished */
#define PEER_TIMEOUT_MS 30000

/* lockstep */
static uint8_t  s_in[2][RING][PAD_BLOCK_SIZE];
static uint32_t s_inTick[2][RING];
static uint8_t  s_inHave[2][RING];
static uint32_t s_tick;                /* session tick about to be simulated */
static uint32_t s_localTop;            /* highest tick we have produced local input for */
static uint32_t s_peerAck;             /* peer has all our input through this tick */
static int      s_peerAckValid;
static uint8_t  s_shadow[PAD_BLOCK_SIZE];  /* this PC's own pad history (keeps edge detection local) */
static int      s_shadowValid;
static uint8_t  s_curP1[PAD_BLOCK_SIZE];   /* guest input for the tick being simulated */

/* save-folder transfer, host -> guest: [u32 count] {char name[48]; u32 size} x count, then the data */
#define XFER_CHUNK   1024
#define XFER_MAX     (16 << 20)
#define XFER_NAME    48
static uint8_t *s_xfer;
static uint32_t s_xferTotal;
static uint8_t *s_xferGot;
static uint32_t s_xferHave, s_xferFirstMissing;
static int      s_xferDone;            /* guest: everything arrived; host: guest confirmed */

/* desync detection */
#define HASH_EVERY 60
static uint64_t s_hash[16];
static uint32_t s_hashTick[16];
static uint32_t s_lastHashTick;
static uint64_t s_lastHash;
static int      s_desynced;

static void net_send(const void *p, int n)
{
    if (s_sock != INVALID_SOCKET && s_havePeer)
        sendto(s_sock, (const char *)p, n, 0, (SOCKADDR *)&s_peer, sizeof s_peer);
}

static void send_simple(uint8_t type)
{
    PkHdr h = { MAGIC, type };
    net_send(&h, sizeof h);
}

/* Sends a keep-alive every 250 ms from its own thread. A window drag (or any stall) freezes the
 * game's main loop, and with it the tick hook; this thread keeps the peer from timing us out. */
static DWORD WINAPI keepalive_thread(LPVOID unused)
{
    (void)unused;
    while (!s_netStop) {
        Sleep(250);
        if (s_state >= S_CONNECTED) send_simple(PK_PING);
    }
    return 0;
}

/* Called from our wait loops: lets Windows see the window as alive (no "Not Responding" ghost)
 * without removing any message, so SDL still gets every event in its own pump. */
static void keep_window_responsive(void)
{
    MSG m;
    PeekMessageA(&m, NULL, 0, 0, PM_NOREMOVE);
}

static int net_open(void)
{
    static int opened;
    WSADATA w;
    SOCKADDR_IN a;
    u_long nb = 1;
    if (opened) return s_sock != INVALID_SOCKET;
    opened = 1;
    if (WSAStartup(MAKEWORD(2, 2), &w)) { mp_log("WSAStartup failed"); return 0; }
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock == INVALID_SOCKET) { mp_log("socket failed %d", WSAGetLastError()); return 0; }
    ioctlsocket(s_sock, FIONBIO, &nb);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)(cfg.mode == MODE_HOST ? cfg.port : 0));
    if (bind(s_sock, (SOCKADDR *)&a, sizeof a)) {
        mp_log("bind failed %d", WSAGetLastError());
        closesocket(s_sock); s_sock = INVALID_SOCKET;
        return 0;
    }
    if (cfg.mode == MODE_GUEST) {
        ADDRINFOA hints = {0}, *res = NULL;
        char port[16];
        hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
        snprintf(port, sizeof port, "%d", cfg.port);
        if (getaddrinfo(cfg.host, port, &hints, &res) || !res) { mp_log("cannot resolve %s", cfg.host); return 0; }
        memcpy(&s_peer, res->ai_addr, sizeof s_peer);
        freeaddrinfo(res);
        s_havePeer = 1;
        s_state = S_CONNECTING;
    } else {
        s_state = S_IDLE;
        mp_log("host: listening on UDP %d", cfg.port);
    }
    CloseHandle(CreateThread(NULL, 0, keepalive_thread, NULL, 0, NULL));
    return 1;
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

static void hexdump(char *out, const uint8_t *p, int n)
{
    static const char hx[] = "0123456789ABCDEF";
    int i;
    for (i = 0; i < n; i++) { out[2 * i] = hx[p[i] >> 4]; out[2 * i + 1] = hx[p[i] & 15]; }
    out[2 * n] = 0;
}

/* Logs every hashed component, so two logs can be diffed after a desync. */
static void log_state_components(uint32_t tick)
{
    char hex[CALENDAR_HASH_BYTES * 2 + 1];
    int k;
    __try {
        mp_log("  [%u] rng %016llX seeds %08X %08X gold %08X", tick,
               (unsigned long long)RF4V(uint64_t, RVA_g_mmixRandomState),
               RF4V(uint32_t, RVA_g_calendarDailyRandomSeed), RF4V(uint32_t, RVA_g_dungeonGenRngState),
               (uint32_t)fnv(0, RF4(RVA_g_goldAndMaterials), 20));
        for (k = 0; k < 3; k++) {
            uint8_t *a = (uint8_t *)party()[k];
            if (!a) continue;
            mp_log("  [%u] p%d x %d y %d face %d hp %d", tick, k, *(int32_t *)(a + ACTOR_X),
                   *(int32_t *)(a + ACTOR_Y), *(int32_t *)(a + ACTOR_FACING),
                   *(void **)(a + ACTOR_STATS) ? **(int32_t **)(a + ACTOR_STATS) : -1);
        }
        {
            uint8_t *cal = RF4V(uint8_t *, RVA_g_calendarTask);
            if (cal && *(uint8_t **)(cal + TASK_WORK_BUFFER)) {
                hexdump(hex, *(uint8_t **)(cal + TASK_WORK_BUFFER), CALENDAR_HASH_BYTES);
                mp_log("  [%u] cal %s", tick, hex);
            }
        }
        {
            uint8_t *fl = RF4V(uint8_t *, RVA_g_gameFlagsBuffer);
            if (fl) mp_log("  [%u] flags %016llX", tick,
                           (unsigned long long)fnv(0, fl + GAMEFLAGS_HDR, GAMEFLAGS_BYTES - GAMEFLAGS_HDR));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        mp_log("  [%u] fault while reading state", tick);
    }
}

/* Hash of the state both PCs must agree on. Pointer reads are guarded. */
static uint64_t state_hash(void)
{
    uint64_t h = 0xCBF29CE484222325ull;
    int k;
    __try {
        h = fnv(h, RF4(RVA_g_mmixRandomState), 8);
        h = fnv(h, RF4(RVA_g_calendarDailyRandomSeed), 4);
        h = fnv(h, RF4(RVA_g_dungeonGenRngState), 4);
        h = fnv(h, RF4(RVA_g_goldAndMaterials), 20);
        for (k = 0; k < 3; k++) {
            uint8_t *a = (uint8_t *)party()[k];
            if (!a) continue;
            h = fnv(h, a + ACTOR_X, 8);
            h = fnv(h, a + ACTOR_FACING, 4);
            if (*(void **)(a + ACTOR_STATS)) h = fnv(h, *(uint8_t **)(a + ACTOR_STATS), 4);
        }
        {
            uint8_t *cal = RF4V(uint8_t *, RVA_g_calendarTask);
            if (cal && *(uint8_t **)(cal + TASK_WORK_BUFFER))
                h = fnv(h, *(uint8_t **)(cal + TASK_WORK_BUFFER), CALENDAR_HASH_BYTES);
        }
        {
            uint8_t *fl = RF4V(uint8_t *, RVA_g_gameFlagsBuffer);
            if (fl) h = fnv(h, fl + GAMEFLAGS_HDR, GAMEFLAGS_BYTES - GAMEFLAGS_HDR);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        h ^= 0xDEAD;
    }
    return h;
}

/* ------------------------------------------------------------------ guest body */

static PreTickFn s_origPreTick;
static void     *s_guestBody;
static volatile LONG s_worldLoaded;    /* a save was applied; cleared when the title boots */
static int      s_arrived;             /* the first arrival after the load has finished */
static int      s_wasArriving;

/* Replaces Task_t+0x30 for the guest's body: feeds that body the guest's input. */
static void __fastcall guest_pretick(void *actor)
{
    if (s_state == S_RUNNING && actor == s_guestBody) {
        uint8_t saved[PAD_BLOCK_SIZE];
        memcpy(saved, RF4(RVA_PadBlock), PAD_BLOCK_SIZE);
        memcpy(RF4(RVA_PadBlock), s_curP1, PAD_BLOCK_SIZE);
        s_origPreTick(actor);
        memcpy(RF4(RVA_PadBlock), saved, PAD_BLOCK_SIZE);
        return;
    }
    s_origPreTick(actor);
}

static void wrap_guest_pretick(void)
{
    uint8_t *task;
    if (!s_guestBody) return;
    task = *(uint8_t **)((uint8_t *)s_guestBody + ACTOR_TASK);
    if (task && *(void **)(task + TASK_HOOK_PRE_TICK) == (void *)s_origPreTick)
        *(void **)(task + TASK_HOOK_PRE_TICK) = (void *)guest_pretick;
}

/* Runs inside the lockstep tick, so both games spawn the body on the same tick. */
static void maybe_spawn_guest(void)
{
    void **p = party();
    uint8_t *host, *g;
    int k, free = -1;

    if (s_guestBody && p[1] != s_guestBody && p[2] != s_guestBody) s_guestBody = NULL;  /* destroyed */
    if (!s_worldLoaded) { s_arrived = 0; s_wasArriving = 0; return; }
    if (!s_arrived) {
        int arriving = (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_ARRIVING) != 0;
        if (arriving != s_wasArriving)
            mp_log("tick %u: arrival flag %d (gsf %08X)", s_tick, arriving, RF4V(uint32_t, RVA_g_globalGameStateFlags));
        if (s_wasArriving && !arriving) s_arrived = 1;
        s_wasArriving = arriving;
    }
    if (!cfg.spawn_guest || !s_arrived || s_guestBody || !in_field()) return;
    for (k = 1; k < 3; k++) if (!p[k]) { free = k; break; }
    if (free < 0) {
        static int warned;
        if (!warned++) mp_log("party slots 1 and 2 are both taken; guest body not spawned");
        return;
    }
    ((CreatePlayerFn)RF4(RVA_Player_CreatePlayerActorTask))(RF4V(void *, RVA_g_gameMainTask));
    g = (uint8_t *)p[free];
    host = (uint8_t *)p[0];
    if (!g) { mp_log("guest body: create failed (slot %d still empty)", free); return; }
    *(int32_t *)(g + ACTOR_X) = *(int32_t *)(host + ACTOR_X) + 0x8000;
    *(int32_t *)(g + ACTOR_Y) = *(int32_t *)(host + ACTOR_Y);
    s_guestBody = g;
    wrap_guest_pretick();
    mp_log("tick %u: guest body spawned in slot %d", s_tick, free);
}

/* The world exists from the moment a save is applied ... */
/* rf3BackupLoadDataApply returns a value its callers test: rf3BackupLoadDataBuild tail-jumps into it,
 * and a zero from there means "corrupt slot" to the load menu, which then runs SaveSlot_Clear on the
 * slot's listing in rf4_sys.sav. The hook must pass the return value through unchanged. */
typedef uint64_t (__fastcall *LoadApplyFn)(char isContinue);
static uint64_t __fastcall load_apply_hook(char isContinue)
{
    uint64_t r = ((LoadApplyFn)RF4(RVA_rf3BackupLoadDataApply))(isContinue);
    s_worldLoaded = 1;
    mp_log("tick %u: save applied (continue=%d) -> %llu", s_tick, isContinue, (unsigned long long)r);
    return r;
}

/* ... until the title boots again (thunk on the boot task's init, see mp_init). */

/* ------------------------------------------------------------------ session */

static void session_start(void)
{
    uint32_t t;
    memset(s_inHave, 0, sizeof s_inHave);
    s_tick = 0;
    s_peerAckValid = 0;
    s_desynced = 0;
    s_lastHashTick = 0;
    memset(s_hashTick, 0xFF, sizeof s_hashTick);
    /* the first `delay` ticks run on neutral (all-zero) input on both PCs */
    for (t = 0; t < (uint32_t)cfg.delay; t++) {
        int pl;
        for (pl = 0; pl < 2; pl++) {
            memset(s_in[pl][t % RING], 0, PAD_BLOCK_SIZE);
            s_inTick[pl][t % RING] = t;
            s_inHave[pl][t % RING] = 1;
        }
    }
    s_localTop = cfg.delay - 1;
    RF4V(uint64_t, RVA_g_mmixRandomState) = s_seed;
    RF4V(uint8_t, RVA_g_asyncLoaderUseTimeBudget) = 0;
    s_state = S_RUNNING;
    mp_log("session started: seed %016llX delay %d, I am P%d", (unsigned long long)s_seed, cfg.delay, s_me);
}

static void despawn_guest(void)
{
    uint8_t *task;
    if (!s_guestBody || (party()[1] != s_guestBody && party()[2] != s_guestBody)) { s_guestBody = NULL; return; }
    task = *(uint8_t **)((uint8_t *)s_guestBody + ACTOR_TASK);
    if (task) *(uint32_t *)(task + TASK_FLAGS) |= 0x100;  /* kill; the destructor clears the slot */
    s_guestBody = NULL;
    mp_log("guest body despawned");
}

static void session_end(const char *why)
{
    if (s_state == S_RUNNING) despawn_guest();
    s_state = S_IDLE;          /* sessions only start on the first frame; after this, play continues solo */
    s_havePeer = 0;
    mp_log("session ended: %s", why);
}

static void send_inputs(void)
{
    uint8_t buf[sizeof(PkInput) + MAX_REDUND * PAD_BLOCK_SIZE];
    PkInput *pk = (PkInput *)buf;
    uint32_t first = s_peerAckValid ? s_peerAck + 1 : 0, t;
    if (s_localTop + 1 - first > MAX_REDUND) first = s_localTop + 1 - MAX_REDUND;
    pk->h.magic = MAGIC; pk->h.type = PK_INPUT;
    pk->hashTick = s_lastHashTick; pk->hash = s_lastHash;
    t = s_tick;   /* ack: highest contiguous tick we hold from the peer */
    while (s_inHave[!s_me][t % RING] && s_inTick[!s_me][t % RING] == t) t++;
    pk->ackTick = t - 1;
    pk->firstTick = first;
    pk->count = 0;
    for (t = first; t <= s_localTop && pk->count < MAX_REDUND; t++)
        memcpy(buf + sizeof(PkInput) + PAD_BLOCK_SIZE * pk->count++, s_in[s_me][t % RING], PAD_BLOCK_SIZE);
    net_send(buf, (int)(sizeof(PkInput) + PAD_BLOCK_SIZE * pk->count));
}

static void check_hash(uint32_t tick, uint64_t h)
{
    int i = (tick / HASH_EVERY) % 16;
    if (!tick || s_hashTick[i] != tick || s_desynced) return;
    if (s_hash[i] != h) {
        s_desynced = 1;
        mp_log("DESYNC at tick %u: mine %016llX peer %016llX", tick,
               (unsigned long long)s_hash[i], (unsigned long long)h);
    }
}

static void xfer_receive(const PkXfer *p, const uint8_t *data, int datalen)
{
    uint32_t c;
    if (!p->total || p->total > XFER_MAX || p->off % XFER_CHUNK || p->len > XFER_CHUNK || datalen < p->len) return;
    if (!s_xfer) {
        s_xferTotal = p->total;
        s_xfer = (uint8_t *)malloc(s_xferTotal);
        s_xferGot = (uint8_t *)calloc((s_xferTotal + XFER_CHUNK - 1) / XFER_CHUNK, 1);
        if (!s_xfer || !s_xferGot) return;
    }
    if (p->total != s_xferTotal || p->off + p->len > s_xferTotal) return;
    c = p->off / XFER_CHUNK;
    if (s_xferGot[c]) return;
    memcpy(s_xfer + p->off, data, p->len);
    s_xferGot[c] = 1;
    s_xferHave++;
    while (s_xferFirstMissing * XFER_CHUNK < s_xferTotal && s_xferGot[s_xferFirstMissing]) s_xferFirstMissing++;
    if (s_xferFirstMissing * XFER_CHUNK >= s_xferTotal) s_xferDone = 1;
}

static void handle_packet(const uint8_t *buf, int n, SOCKADDR_IN *from)
{
    const PkHdr *h = (const PkHdr *)buf;
    if (n < (int)sizeof(PkHdr) || h->magic != MAGIC) return;
    if (s_havePeer && (memcmp(&from->sin_addr, &s_peer.sin_addr, 4) || from->sin_port != s_peer.sin_port))
        return;  /* not our peer */
    s_lastHeard = GetTickCount();

    switch (h->type) {
    case PK_HELLO:
        if (cfg.mode == MODE_HOST && n >= (int)sizeof(PkHello) && s_state == S_IDLE) {
            const PkHello *p = (const PkHello *)buf;
            PkWelcome w = { { MAGIC, PK_WELCOME }, PROTO, 0, 0, 0 };
            w.accepted = p->proto == PROTO && p->exeStamp == s_exeStamp && p->exeSize == s_exeSize;
            w.seed = s_seed;
            w.delay = cfg.delay;
            s_peer = *from; s_havePeer = 1;
            net_send(&w, sizeof w);
            if (w.accepted) {
                s_state = S_CONNECTED;
                mp_log("guest connected from %s; sending the save folder", inet_ntoa(from->sin_addr));
            } else {
                mp_log("guest rejected: proto %u exe %08X/%u (mine %08X/%u)",
                       p->proto, p->exeStamp, p->exeSize, s_exeStamp, s_exeSize);
                s_havePeer = 0;
            }
        } else if (cfg.mode == MODE_HOST && s_state == S_CONNECTED) {
            PkWelcome w = { { MAGIC, PK_WELCOME }, PROTO, 1, 0, 0 };   /* our WELCOME was lost */
            w.seed = s_seed; w.delay = cfg.delay;
            net_send(&w, sizeof w);
        }
        break;
    case PK_WELCOME:
        if (cfg.mode == MODE_GUEST && s_state == S_CONNECTING && n >= (int)sizeof(PkWelcome)) {
            const PkWelcome *w = (const PkWelcome *)buf;
            if (!w->accepted) { mp_log("host rejected us (different game version or protocol)"); s_state = S_IDLE; break; }
            s_seed = w->seed;
            cfg.delay = (int)w->delay;
            s_state = S_CONNECTED;
            mp_log("connected; receiving the host's save folder");
        }
        break;
    case PK_XFER:
        if (cfg.mode == MODE_GUEST && s_state == S_CONNECTED && n >= (int)sizeof(PkXfer))
            xfer_receive((const PkXfer *)buf, buf + sizeof(PkXfer), n - (int)sizeof(PkXfer));
        break;
    case PK_XFERSTAT:
        if (cfg.mode == MODE_HOST && n >= (int)sizeof(PkXferStat)) {
            const PkXferStat *p = (const PkXferStat *)buf;
            s_xferFirstMissing = p->firstMissing;
            if (p->done && !s_xferDone) { s_xferDone = 1; mp_log("guest has the save folder"); }
        }
        break;
    case PK_READY:
        s_peerReady = 1;
        break;
    case PK_INPUT:
        if (s_state == S_RUNNING && n >= (int)sizeof(PkInput)) {
            const PkInput *p = (const PkInput *)buf;
            int other = !s_me, i;
            if (n < (int)(sizeof(PkInput) + p->count * PAD_BLOCK_SIZE)) return;
            for (i = 0; i < p->count; i++) {
                uint32_t t = p->firstTick + i;
                if (t < s_tick || t >= s_tick + RING - 16) continue;
                memcpy(s_in[other][t % RING], buf + sizeof(PkInput) + i * PAD_BLOCK_SIZE, PAD_BLOCK_SIZE);
                s_inTick[other][t % RING] = t;
                s_inHave[other][t % RING] = 1;
            }
            if (p->ackTick != 0xFFFFFFFFu && (!s_peerAckValid || (int32_t)(p->ackTick - s_peerAck) > 0)) {
                s_peerAck = p->ackTick; s_peerAckValid = 1;
            }
            check_hash(p->hashTick, p->hash);
        }
        break;
    case PK_VIDEOEND:
        if (n >= (int)sizeof(PkVideoEnd) && ((const PkVideoEnd *)buf)->seq > s_peerVideoEnded)
            s_peerVideoEnded = ((const PkVideoEnd *)buf)->seq;
        break;
    case PK_BYE:
        if (s_state == S_RUNNING || s_state == S_CONNECTED) session_end("peer left");
        break;
    }
}

static void net_poll(void)
{
    uint8_t buf[2048];
    SOCKADDR_IN from;
    int fl = sizeof from, n;
    if (s_sock == INVALID_SOCKET) return;
    while ((n = recvfrom(s_sock, (char *)buf, sizeof buf, 0, (SOCKADDR *)&from, &fl)) > 0) {
        handle_packet(buf, n, &from);
        fl = sizeof from;
    }
    if (cfg.mode == MODE_GUEST && s_state == S_CONNECTING && GetTickCount() - s_lastHello > 500) {
        PkHello hp = { { MAGIC, PK_HELLO }, PROTO, s_exeStamp, s_exeSize };
        net_send(&hp, sizeof hp);
        s_lastHello = GetTickCount();
    }
}

static int key_down(int vk)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId() && (GetAsyncKeyState(vk) & 0x8000);
}

/* ------------------------------------------------------------------ save folder (storage redirect) */

/* MageEngine_GetStoragePath builds the save folder from SHGetFolderPathA(CSIDL_APPDATA) +
 * "/Rune Factory 4 Special" (its only input). The guest redirects that base to
 * <game>\rf4mp\guest, fills it with the host's files, and so boots, lists and loads exactly what the
 * host has. The guest's own saves are never read or written. */
#define STORAGE_PRODUCT "Rune Factory 4 Special"
typedef HRESULT (WINAPI *SHGetFolderPathAFn)(HWND, int, HANDLE, DWORD, LPSTR);
static SHGetFolderPathAFn s_origSHGetFolderPathA;
static char s_realStorage[MAX_PATH];     /* <appdata>\Rune Factory 4 Special */

static int is_save_file(const char *name)
{
    return !_strnicmp(name, "rf4_", 4) && strlen(name) > 4 && !_stricmp(name + strlen(name) - 4, ".sav");
}

/* Host: pack every rf4_*.sav of the real save folder. */
static int xfer_pack_host_saves(void)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pattern[MAX_PATH], path[MAX_PATH];
    uint32_t count = 0, total = 4, off;
    snprintf(pattern, sizeof pattern, "%s\\rf4_*.sav", s_realStorage);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) { mp_log("no saves in %s", s_realStorage); return 0; }
    do {
        if (is_save_file(fd.cFileName) && strlen(fd.cFileName) < XFER_NAME) { count++; total += XFER_NAME + 4 + fd.nFileSizeLow; }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (total > XFER_MAX || !(s_xfer = (uint8_t *)malloc(total))) return 0;
    *(uint32_t *)s_xfer = count;
    off = 4 + count * (XFER_NAME + 4);
    count = 0;
    h = FindFirstFileA(pattern, &fd);
    do {
        FILE *f;
        uint8_t *ent;
        if (!is_save_file(fd.cFileName) || strlen(fd.cFileName) >= XFER_NAME) continue;
        ent = s_xfer + 4 + count * (XFER_NAME + 4);
        memset(ent, 0, XFER_NAME);
        strcpy((char *)ent, fd.cFileName);
        snprintf(path, sizeof path, "%s\\%s", s_realStorage, fd.cFileName);
        if (!(f = fopen(path, "rb"))) continue;
        *(uint32_t *)(ent + XFER_NAME) = (uint32_t)fread(s_xfer + off, 1, fd.nFileSizeLow, f);
        fclose(f);
        off += *(uint32_t *)(ent + XFER_NAME);
        count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    *(uint32_t *)s_xfer = count;
    s_xferTotal = off;
    mp_log("save folder packed: %u files, %u bytes", count, off);
    return 1;
}

/* Guest: write the received files into the redirected folder. */
static int xfer_unpack(const char *folder)
{
    uint32_t count = *(uint32_t *)s_xfer, i, off = 4 + count * (XFER_NAME + 4);
    char path[MAX_PATH];
    CreateDirectoryA(folder, NULL);
    for (i = 0; i < count; i++) {
        uint8_t *ent = s_xfer + 4 + i * (XFER_NAME + 4);
        uint32_t size = *(uint32_t *)(ent + XFER_NAME);
        FILE *f;
        ent[XFER_NAME - 1] = 0;
        if (off + size > s_xferTotal || strpbrk((char *)ent, "\\/:") || !is_save_file((char *)ent)) return 0;
        snprintf(path, sizeof path, "%s\\%s", folder, (char *)ent);
        if (!(f = fopen(path, "wb"))) return 0;
        fwrite(s_xfer + off, 1, size, f);
        fclose(f);
        off += size;
    }
    mp_log("host save folder written: %u files", count);
    return 1;
}

static void delete_old_saves(const char *folder)
{
    WIN32_FIND_DATAA fd;
    HANDLE h;
    char pattern[MAX_PATH], path[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s\\rf4_*.sav", folder);
    if ((h = FindFirstFileA(pattern, &fd)) == INVALID_HANDLE_VALUE) return;
    do {
        snprintf(path, sizeof path, "%s\\%s", folder, fd.cFileName);
        DeleteFileA(path);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

/* Guest, inside the first SHGetFolderPathA: connect and receive the host's save folder. */
static int guest_join(void)
{
    DWORD start = GetTickCount(), lastStat = 0, lastLog = start;
    if (!net_open()) return 0;
    mp_log("guest: connecting to %s:%d", cfg.host, cfg.port);
    while (!s_xferDone) {
        DWORD now = GetTickCount();
        net_poll();
        if (s_state == S_IDLE) return 0;                       /* rejected */
        if (s_state == S_CONNECTED && now - lastStat >= 50) {
            PkXferStat st = { { MAGIC, PK_XFERSTAT }, s_xferHave, s_xferFirstMissing, 0 };
            net_send(&st, sizeof st);
            lastStat = now;
        }
        if (now - lastLog > 5000) {
            mp_log(s_state == S_CONNECTING ? "  still connecting (is the host running?)"
                                           : "  received %u of %u bytes", s_xferHave * XFER_CHUNK, s_xferTotal);
            lastLog = now;
        }
        if (now - start > 120000) { mp_log("could not join within 2 minutes"); return 0; }
        Sleep(1);
    }
    {
        PkXferStat st = { { MAGIC, PK_XFERSTAT }, s_xferHave, s_xferFirstMissing, 1 };
        int i;
        for (i = 0; i < 5; i++) net_send(&st, sizeof st);
    }
    return 1;
}

static HRESULT WINAPI storage_hook(HWND hwnd, int csidl, HANDLE token, DWORD flags, LPSTR out)
{
    static int done;
    char base[MAX_PATH], folder[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    HRESULT hr = s_origSHGetFolderPathA(hwnd, csidl, token, flags, out);
    if ((csidl & 0xFF) != 0x1A || hr < 0 || done) return hr;
    done = 1;
    if (cfg.storage[0]) {   /* explicit base folder (holds "Rune Factory 4 Special"), e.g. a test copy */
        strcpy(out, cfg.storage);
        mp_log("storage base set to %s", cfg.storage);
    }
    snprintf(s_realStorage, sizeof s_realStorage, "%s\\%s", out, STORAGE_PRODUCT);
    if (cfg.mode != MODE_GUEST) return hr;

    snprintf(base, sizeof base, "%s\\rf4mp", s_dir);
    CreateDirectoryA(base, NULL);
    snprintf(base, sizeof base, "%s\\rf4mp\\guest", s_dir);
    CreateDirectoryA(base, NULL);
    snprintf(folder, sizeof folder, "%s\\%s", base, STORAGE_PRODUCT);
    CreateDirectoryA(folder, NULL);
    if (!guest_join() || (delete_old_saves(folder), !xfer_unpack(folder))) {
        mp_log("joining failed; starting solo with your own saves");
        session_end("join failed");
        return hr;
    }
    /* keep the guest's own display / key settings */
    snprintf(src, sizeof src, "%s\\Settings.plist", s_realStorage);
    snprintf(dst, sizeof dst, "%s\\Settings.plist", folder);
    CopyFileA(src, dst, FALSE);
    strcpy(out, base);
    mp_log("save folder redirected to %s", folder);
    return hr;
}

/* ------------------------------------------------------------------ first frame: session start */

/* Host: stream the packed save folder, paced, from where the guest is missing data. */
static void xfer_send_burst(void)
{
    static uint32_t cursor;
    uint8_t buf[sizeof(PkXfer) + XFER_CHUNK];
    PkXfer *p = (PkXfer *)buf;
    uint32_t chunks = (s_xferTotal + XFER_CHUNK - 1) / XFER_CHUNK;
    int i;
    if (!s_xfer || s_xferDone || s_state != S_CONNECTED) return;
    if (cursor < s_xferFirstMissing) cursor = s_xferFirstMissing;
    for (i = 0; i < 16; i++) {
        if (cursor >= chunks) cursor = s_xferFirstMissing;
        p->h.magic = MAGIC; p->h.type = PK_XFER;
        p->total = s_xferTotal;
        p->off = cursor * XFER_CHUNK;
        p->len = (uint16_t)(p->off + XFER_CHUNK <= s_xferTotal ? XFER_CHUNK : s_xferTotal - p->off);
        memcpy(buf + sizeof(PkXfer), s_xfer + p->off, p->len);
        net_send(buf, (int)(sizeof(PkXfer) + p->len));
        cursor++;
    }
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

/* Both games block in their first frame until the other one is there too, then start on tick 0. */
static void first_frame_rendezvous(void)
{
    DWORD start = GetTickCount(), lastReady = 0, lastLog = start;
    PkHdr ready = { MAGIC, PK_READY };
    int haveSave;

    if (cfg.mode == MODE_HOST) {
        if (!net_open()) return;
        s_seed = RF4V(uint64_t, RVA_g_mmixRandomState);
        haveSave = xfer_pack_host_saves();
        if (!haveSave) mp_log("hosting without a save folder transfer");
        set_title("Rune Factory 4 Special - waiting for player 2 (F10: play solo)");
        mp_log("waiting for a guest (F10 plays solo)");
    } else {
        if (s_state != S_CONNECTED) return;    /* join failed earlier: solo */
        set_title("Rune Factory 4 Special - waiting for the host");
    }

    for (;;) {
        DWORD now = GetTickCount();
        net_poll();
        if (cfg.mode == MODE_HOST) {
            xfer_send_burst();
            if (key_down(VK_F10) || (cfg.lobby_secs && now - start > (DWORD)cfg.lobby_secs * 1000)) {
                if (s_state == S_CONNECTED) send_simple(PK_BYE);
                session_end("host chose to play solo");
                break;
            }
        }
        if (s_state == S_IDLE && cfg.mode == MODE_GUEST) break;          /* host left */
        if (s_state == S_CONNECTED && (cfg.mode == MODE_GUEST || s_xferDone || !s_xfer)) {
            if (now - lastReady >= 100) { send_simple(PK_READY); lastReady = now; }
            if (s_peerReady) {
                int i;
                for (i = 0; i < 5; i++) net_send(&ready, sizeof ready);
                session_start();
                break;
            }
        }
        if (s_state == S_CONNECTED && (LONG)(GetTickCount() - s_lastHeard) > PEER_TIMEOUT_MS) {
            session_end("peer silent before the start");
            break;
        }
        if (now - lastLog > 10000) { mp_log("  still waiting (state %d)", s_state); lastLog = now; }
        keep_window_responsive();
        Sleep(1);
    }
    set_title("Rune Factory 4 Special");
}

/* ------------------------------------------------------------------ RNG fence around rendering */

/* The draw-list setup (skipped on slow frames) and the Muteki screen render (particles, UI redraw)
 * may draw from g_mmixRandomState, and how often they run depends on frame rate. Each is wrapped so
 * any draw is undone; the simulation never sees it. */
typedef void (__fastcall *VoidFn)(void);
typedef uint64_t (__fastcall *RenderScreenFn)(void *app, uint64_t screen);
static uint32_t s_renderRngDraws;

static void fence_end(uint64_t before, const char *who)
{
    if (RF4V(uint64_t, RVA_g_mmixRandomState) != before) {
        if (s_renderRngDraws++ < 5) mp_log("rng fence: %s drew from the gameplay RNG (undone)", who);
        RF4V(uint64_t, RVA_g_mmixRandomState) = before;
    }
}

static void __fastcall drawlists_hook(void)
{
    uint64_t r = RF4V(uint64_t, RVA_g_mmixRandomState);
    ((VoidFn)RF4(RVA_Renderer_BeginFrameSetupDualScreenDrawLists))();
    if (s_state == S_RUNNING) fence_end(r, "draw-list setup");
}

static uint64_t __fastcall render_screen_hook(void *app, uint64_t screen)
{
    uint64_t r = RF4V(uint64_t, RVA_g_mmixRandomState), ret;
    ret = ((RenderScreenFn)RF4(RVA_MutekiApplication_RenderScreen))(app, screen);
    if (s_state == S_RUNNING) fence_end(r, "screen render");
    return ret;
}

/* ------------------------------------------------------------------ movies */

static void send_video_end(uint32_t seq)
{
    PkVideoEnd v = { { MAGIC, PK_VIDEOEND }, seq };
    int i;
    for (i = 0; i < 3; i++) net_send(&v, sizeof v);
}

static InputTickFn s_origInputTick;

/* Replaces the movie loop's own input poll (RF4S.exe+0x3C5732). A skippable movie ends when the
 * edge word Input_GetButtonsReleasedEdge(0)[1] (+0xE98D3C) has the confirm bit 0x200; inject it once the peer's movie has ended. */
static void __fastcall video_input_hook(void *block)
{
    s_origInputTick(block);
    if (s_state != S_RUNNING) return;
    if (!s_inVideo) { s_inVideo = 1; s_videoSeq++; mp_log("tick %u: movie %u started", s_tick, s_videoSeq); }
    net_poll();
    keep_window_responsive();
    if (s_peerVideoEnded >= s_videoSeq)
        RF4V(uint32_t, RVA_VideoSkipEdgeWord) |= 0x200;
}

/* ------------------------------------------------------------------ the tick hook */

static void __fastcall tick_hook(void *block)
{
    static int firstFrame = 1;
    uint8_t *pad = (uint8_t *)RF4(RVA_PadBlock);
    uint32_t slot;

    if (block) { s_origInputTick(block); return; }  /* explicit-block calls are not the frame poll */
    if (cfg.mode == MODE_OFF) { s_origInputTick(block); return; }

    /* poll the local pad against this PC's own history, so edges stay local */
    if (s_shadowValid) memcpy(pad, s_shadow, PAD_BLOCK_SIZE);
    s_origInputTick(block);
    memcpy(s_shadow, pad, PAD_BLOCK_SIZE);
    s_shadowValid = 1;

    if (firstFrame) { firstFrame = 0; first_frame_rendezvous(); }
    net_poll();
    if (s_inVideo) {   /* the movie loop returned: tell the peer, whose same movie is then skipped */
        s_inVideo = 0;
        send_video_end(s_videoSeq);
        mp_log("tick %u: movie %u ended", s_tick, s_videoSeq);
    }
    if (s_state == S_RUNNING && key_down(VK_F10) && key_down(VK_SHIFT)) { send_simple(PK_BYE); session_end("Shift+F10"); }
    if (s_state != S_RUNNING) return;

    /* this frame's local input is for tick s_tick + delay */
    s_localTop = s_tick + cfg.delay;
    slot = s_localTop % RING;
    memcpy(s_in[s_me][slot], s_shadow, PAD_BLOCK_SIZE);
    s_inTick[s_me][slot] = s_localTop;
    s_inHave[s_me][slot] = 1;

    /* wait until both inputs for s_tick are known */
    slot = s_tick % RING;
    {
        DWORD start = GetTickCount(), lastSend = 0, lastLog = start;
        while (!(s_inHave[!s_me][slot] && s_inTick[!s_me][slot] == s_tick)) {
            DWORD now = GetTickCount();
            if (now - lastSend >= 16) { send_inputs(); lastSend = now; }
            Sleep(1);
            net_poll();
            keep_window_responsive();
            if (s_state != S_RUNNING) return;
            if (now - lastLog > 2000) {
                mp_log("tick %u: peer paused %lus (alive %ldms ago)", s_tick, (now - start) / 1000,
                       (LONG)(GetTickCount() - s_lastHeard));
                lastLog = now;
            }
            if ((LONG)(GetTickCount() - s_lastHeard) > PEER_TIMEOUT_MS) {
                send_simple(PK_BYE);
                session_end("peer silent for 30 s");
                return;
            }
        }
    }

    /* desync hash of the state left by the previous tick */
    if (s_tick && s_tick % HASH_EVERY == 0) {
        int i = (s_tick / HASH_EVERY) % 16;
        s_hash[i] = state_hash(); s_hashTick[i] = s_tick;
        s_lastHash = s_hash[i]; s_lastHashTick = s_tick;
        if (getenv("RF4MP_TRACE")) log_state_components(s_tick);
    }

    /* P0 drives the global block (menus, UI, host body); P1 goes to the guest body's pre-tick */
    memcpy(pad, s_in[0][slot], PAD_BLOCK_SIZE);
    memcpy(s_curP1, s_in[1][slot], PAD_BLOCK_SIZE);
    s_inHave[0][slot] = s_inHave[1][slot] = 0;

    maybe_spawn_guest();
    wrap_guest_pretick();

    send_inputs();
    if (s_tick % (getenv("RF4MP_TRACE") ? 120 : 3600) == 0)
        mp_log("tick %u: world %d arrived %d field %d gsf %08X scene %p map %p, party %p %p %p", s_tick,
               (int)s_worldLoaded, s_arrived, in_field(), RF4V(uint32_t, RVA_g_globalGameStateFlags),
               RF4V(void *, RVA_g_currentScene), RF4V(void *, RVA_g_currentMapTask),
               party()[0], party()[1], party()[2]);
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
    GetModuleFileNameA(NULL, s_dir, sizeof s_dir);
    if ((slash = strrchr(s_dir, '\\'))) *slash = 0;
    load_config();
    {
        char path[MAX_PATH];
        snprintf(path, sizeof path, "%s\\rf4mp_%s.log", s_dir,
                 cfg.mode == MODE_HOST ? "host" : cfg.mode == MODE_GUEST ? "guest" : "solo");
        s_log = fopen(path, "w");
        snprintf(path, sizeof path, "%s\\rf4mp.ini", s_dir);
        fixes_apply(path);
    }
    if (cfg.mode == MODE_OFF) { mp_log("multiplayer off"); return; }
    nt = (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew);
    s_exeStamp = nt->FileHeader.TimeDateStamp;
    s_exeSize = nt->OptionalHeader.SizeOfImage;
    s_me = cfg.mode == MODE_GUEST ? 1 : 0;
    mp_log("rf4mp loaded: mode %s, exe %08X/%u", cfg.mode == MODE_HOST ? "host" : "guest", s_exeStamp, s_exeSize);

    s_origInputTick = (InputTickFn)RF4(RVA_Input_TickPadStickPointerAndMotion);
    s_origPreTick = (PreTickFn)RF4(RVA_Player_PreTick);
    if (!hook_call(RVA_TickCallSite, RVA_Input_TickPadStickPointerAndMotion, (void *)tick_hook)) {
        mp_log("tick hook failed (unknown RF4S.exe version?); multiplayer disabled");
        cfg.mode = MODE_OFF;
        return;
    }
    if (!(s_origSHGetFolderPathA = (SHGetFolderPathAFn)hook_import("SHELL32.dll", "SHGetFolderPathA", (void *)storage_hook)))
        mp_log("storage hook failed; the guest would load its own saves");
    if (!hook_call(RVA_DrawListsCallSite, RVA_Renderer_BeginFrameSetupDualScreenDrawLists, (void *)drawlists_hook)
        || !hook_call(RVA_RenderScreenCallSite, RVA_MutekiApplication_RenderScreen, (void *)render_screen_hook))
        mp_log("rng fence hooks failed");
    {
        static const uint32_t sites[] = { RVA_ApplySite_BootMainWorld, RVA_ApplySite_LoadDataBuild,
                                          RVA_ApplySite_TitleCharSelect };
        int i, ok = 0;
        for (i = 0; i < 3; i++) ok += hook_call(sites[i], RVA_rf3BackupLoadDataApply, (void *)load_apply_hook);
        if (ok != 3) mp_log("save-apply hooks: only %d/3", ok);
    }
    if (!hook_title_boot()) mp_log("title boot hook failed; the guest body may outlive a return to title");
    if (!hook_call(RVA_VideoLoopInputCallSite, RVA_Input_TickPadStickPointerAndMotion, (void *)video_input_hook))
        mp_log("movie hook failed; a player may wait out the other's movies");
    {
        /* Cutscene_PlayVideoById only tests the skip button for skippable movies (jz on r15b). In a
         * session every movie is skippable, so a skip, or the peer's movie ending, ends it for both. */
        static const uint8_t jz[] = { 0x74, 0x16 }, nop2[] = { 0x90, 0x90 };
        patch_bytes(RVA_VideoSkippableBranch, jz, nop2, 2, "movies skippable in sessions");
    }
    {
        /* Engine_TickFrameTimingInputAndMotion: menu/fade "ticks elapsed" is always 1, never QPC-derived */
        static const uint8_t jz[] = { 0x74, 0x0C }, nop2[] = { 0x90, 0x90 };
        patch_bytes(RVA_FrameTickDeltaBranch, jz, nop2, 2, "frame tick delta = 1");
    }
    mp_log("hooks installed");
}

void mp_shutdown(void)
{
    s_netStop = 1;
    if (s_state == S_RUNNING || s_state == S_CONNECTED) send_simple(PK_BYE);
    if (s_log) { mp_log("unloaded"); fclose(s_log); s_log = NULL; }
}
