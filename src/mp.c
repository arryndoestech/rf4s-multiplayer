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
#include "sidecar.h"
#include "guest_tools.h"
#include "guest_world.h"
#include "guest_sleep.h"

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

enum { MODE_OFF, MODE_HOST, MODE_GUEST, MODE_LOCAL };   /* LOCAL: one game, scripted guest, no network */

static struct {
    int  mode;
    char host[128];
    int  port;
    int  delay;        /* input delay in ticks */
    int  spawn_guest;  /* spawn the guest body in the field */
    int  lobby_secs;   /* host: how long the first frame waits for a guest (0 = until F10) */
    char storage[MAX_PATH];  /* optional: use this folder instead of %APPDATA% (testing on copies) */
    uint64_t guest_id;       /* this PC's player identity in sidecar records (generated once) */
    int  view_follow;        /* 1: each PC's view follows its own player (the HUD is held in place) */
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
    cfg.mode = !_stricmp(buf, "host") ? MODE_HOST : !_stricmp(buf, "guest") ? MODE_GUEST
             : !_stricmp(buf, "local") ? MODE_LOCAL : MODE_OFF;
    cfg_str("host", "127.0.0.1", cfg.host, sizeof cfg.host, ini);
    cfg.port        = cfg_int("port", 47774, ini);
    cfg.delay       = cfg_int("input_delay", 3, ini);
    cfg.spawn_guest = cfg_int("spawn_guest_body", 1, ini);
    cfg.lobby_secs  = cfg_int("lobby_seconds", 0, ini);
    cfg_str("storage", "", cfg.storage, sizeof cfg.storage, ini);
    cfg.view_follow = cfg_int("view_follow", 1, ini);
    {
        char id[32];
        cfg_str("guest_id", "", id, sizeof id, ini);
        cfg.guest_id = _strtoui64(id, NULL, 16);
        if (!cfg.guest_id) {   /* first run: make one and keep it */
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            cfg.guest_id = ((uint64_t)GetTickCount() << 32) ^ (uint64_t)q.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 16);
            cfg.guest_id |= 1;
            snprintf(id, sizeof id, "%016llX", (unsigned long long)cfg.guest_id);
            WritePrivateProfileStringA("mp", "guest_id", id, ini);
        }
    }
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
#define PROTO      3
#define RING       256
#define MAX_REDUND 6

enum { PK_HELLO = 1, PK_WELCOME, PK_READY, PK_INPUT, PK_BYE, PK_XFER, PK_XFERSTAT, PK_PING, PK_VIDEOEND };
enum { S_IDLE, S_CONNECTING, S_CONNECTED, S_RUNNING };

#pragma pack(push, 1)
typedef struct { uint32_t magic; uint8_t type; } PkHdr;
typedef struct { PkHdr h; uint32_t proto, exeStamp, exeSize; uint64_t guestId; } PkHello;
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
static uint64_t    s_peerGuestId;      /* host: the connected guest's id */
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

/* ---- guest state in the per-slot sidecar (DESIGN.md section 6) ----
 * Payload v1 = what the guest body owns today: live stats (stats+0..+27), the 100-byte progression
 * record (stats+416..+515: base stats, level u16 at +440, xp u32 at +444), the 40 skills
 * {u32 level, u32 xp} behind actor+0x138, the held item (actor+496, 28 B), outfit (actor+488),
 * gender (actor+568 bit 0x8000000) and watering-can charges (ActorInner+1855). Inventory follows
 * in M5 (the body still shares the host's g_itemDatabase pages). */
#define GUEST_PAYLOAD_VERSION 2
#define ITEM_REC   28                  /* the 28-byte item record at the start of every 48-byte slot */
#define SLOT_SIZE  48
#define EQUIP_SLOTS 11
#define BAG_SLOTS   60
#define RUNE_SLOTS  30
#pragma pack(push, 1)
typedef struct {
    uint16_t version, bag_slot_count;
    uint8_t  stats_live[28];
    uint8_t  record[100];
    uint8_t  skills[320];
    uint8_t  held[28];
    uint16_t outfit;
    uint8_t  is_frey;
    uint8_t  watering_can;
    uint8_t  equip[EQUIP_SLOTS][ITEM_REC];   /* 0 carried, 1 weapon/tool, 2 shield, 3 accessory, 4 body, 5 helm, 6 boots, 7..10 spells */
    uint8_t  bag[BAG_SLOTS][ITEM_REC];
    uint8_t  rune[RUNE_SLOTS][ITEM_REC];
} GuestPayloadV1;   /* name kept for the call sites; layout = version 2 */
#pragma pack(pop)

/* ---- the guest's own item pages (DESIGN.md section 6) ----
 * Same layout as the host's g_itemDatabase pages (built by ItemDatabase_AllocateAndInit +0x3FBE0):
 * a 24-byte header (+0 -> slot array, +8 u16 slot count, +11 type, +16 table) and 48-byte slots
 * (+0 28-byte item record, +28 flags, +32 -> header). The guest's ActorInner +1656/+1664/+1672 point
 * here, so all actor-based code (stats, attacks, models, spells, pickups) uses the guest's items. */
#define PAGE_EQUIP_BYTES 0x280
#define PAGE_BAG_BYTES   0xBB0
#define PAGE_RUNE_BYTES  0x610
static __declspec(align(16)) uint8_t s_pgEquip[PAGE_EQUIP_BYTES], s_pgBag[PAGE_BAG_BYTES], s_pgRune[PAGE_RUNE_BYTES];
static uint8_t s_guestRecord[100];     /* the guest's own copy of the g_playerEquipmentBonus record */
static int     s_guestRecordValid;
static int     s_creatingGuest;        /* Player_CreatePlayerActorTask is running for the guest */

/* Copy a host page byte for byte, then re-point everything that pointed into it at the copy. */
static void clone_page(uint8_t *dst, const uint8_t *src, size_t bytes, int slots)
{
    int i;
    memcpy(dst, src, bytes);
    if (*(const uint8_t **)src == src + 24) *(uint8_t **)dst = dst + 24;
    for (i = 0; i < slots; i++) {
        uint8_t *slot = dst + 24 + SLOT_SIZE * i;
        if (*(const uint8_t **)(slot + 32) == src) *(uint8_t **)(slot + 32) = dst;
    }
}

/* Builds the guest's pages from the host's (layout, flags) and fills the item records from `g`
 * (or, for a fresh guest, a copy of the host's worn gear and an empty bag). Runs in the lockstep tick
 * on both PCs, so both build the same pages. */
static void build_guest_pages(uint8_t *guest, const GuestPayloadV1 *g)
{
    uint8_t *hinner = *(uint8_t **)((uint8_t *)party()[0] + ACTOR_INNER), *ginner = *(uint8_t **)(guest + ACTOR_INNER);
    const uint8_t *hEquip, *hBag, *hRune;
    int i;
    if (!hinner || !ginner) return;
    hEquip = *(uint8_t **)(hinner + INNER_EQUIP_PAGE);
    hBag = *(uint8_t **)(hinner + INNER_BAG_PAGE);
    hRune = *(uint8_t **)(hinner + INNER_RUNE_PAGE);
    if (!hEquip || !hBag || !hRune) { mp_log("guest pages: host pages missing; guest shares the host's items"); return; }
    clone_page(s_pgEquip, hEquip, PAGE_EQUIP_BYTES, EQUIP_SLOTS);
    clone_page(s_pgBag, hBag, PAGE_BAG_BYTES, BAG_SLOTS);
    clone_page(s_pgRune, hRune, PAGE_RUNE_BYTES, RUNE_SLOTS);
    for (i = 0; i < EQUIP_SLOTS; i++) {
        uint8_t *rec = s_pgEquip + 24 + SLOT_SIZE * i;
        if (g) memcpy(rec, g->equip[i], ITEM_REC);
        else if (i == 0 || i >= 7) memset(rec, 0, ITEM_REC);   /* fresh: keep the worn gear, drop carried/spells */
    }
    for (i = 0; i < BAG_SLOTS; i++) {
        uint8_t *rec = s_pgBag + 24 + SLOT_SIZE * i;
        if (g) memcpy(rec, g->bag[i], ITEM_REC); else memset(rec, 0, ITEM_REC);
    }
    for (i = 0; i < RUNE_SLOTS; i++) {
        uint8_t *rec = s_pgRune + 24 + SLOT_SIZE * i;
        if (g) memcpy(rec, g->rune[i], ITEM_REC); else memset(rec, 0, ITEM_REC);
    }
    if (g && g->bag_slot_count && g->bag_slot_count <= BAG_SLOTS) *(uint16_t *)(s_pgBag + 8) = g->bag_slot_count;
    *(uint8_t **)(ginner + INNER_EQUIP_PAGE) = s_pgEquip;
    *(uint8_t **)(ginner + INNER_BAG_PAGE) = s_pgBag;
    *(uint8_t **)(ginner + INNER_RUNE_PAGE) = s_pgRune;
    ((PreTickFn)RF4(RVA_Actor_ReapplyEquipmentAndRecomputeStats))(guest);   /* models, quick-slots, stats */
}

static int is_guest_actor(void *actor)
{
    return actor && actor != party()[0] && (actor == s_guestBody || s_creatingGuest);
}

/* The 100-byte g_playerEquipmentBonus record (HP, RP, base stats, level, xp, flags) is global and is
 * copied into an actor's stats+416 by Equipment_ApplyBonuses, and back by Save_SerializePlayerEquipment,
 * for ANY player-type actor. Without this swap the guest starts with the host's record, and destroying
 * the guest body writes the guest's record over the host's. */
typedef uint64_t (__fastcall *ActorFn)(void *actor);
static uint64_t __fastcall apply_bonuses_hook(void *actor)
{
    uint8_t host[100], *glob = (uint8_t *)RF4(RVA_g_playerEquipmentBonus);
    uint64_t r;
    if (!is_guest_actor(actor) || !s_guestRecordValid) return ((ActorFn)RF4(RVA_Equipment_ApplyBonuses))(actor);
    memcpy(host, glob, 100);
    memcpy(glob, s_guestRecord, 100);
    r = ((ActorFn)RF4(RVA_Equipment_ApplyBonuses))(actor);
    memcpy(glob, host, 100);
    return r;
}
static uint64_t __fastcall serialize_equipment_hook(void *actor)
{
    uint8_t host[100], *glob = (uint8_t *)RF4(RVA_g_playerEquipmentBonus);
    uint64_t r;
    if (!is_guest_actor(actor)) return ((ActorFn)RF4(RVA_Save_SerializePlayerEquipment))(actor);
    memcpy(host, glob, 100);
    r = ((ActorFn)RF4(RVA_Save_SerializePlayerEquipment))(actor);
    memcpy(s_guestRecord, glob, 100);
    s_guestRecordValid = 1;
    memcpy(glob, host, 100);
    return r;
}

static char s_realStorage[MAX_PATH];     /* <storage base>\Rune Factory 4 Special */
static char s_effStorage[MAX_PATH];      /* the folder the game really uses (guest: the redirected copy) */
static float    s_viewOff[2];        /* per-PC render view offset (camera section) */
static float    s_viewCentre[2];     /* eased absolute centre of this PC's view (world units) */
static int      s_viewCentreValid;
static int      s_guestMenu;          /* guest menu: 1 requested, 2 swapped (open) */
static int      s_curSlotFile = -1;   /* save file number (1..40) of the world being played */
static GuestPayloadV1 s_pendingGuest; /* loaded from the sidecar, applied when the body spawns */
static int      s_havePendingGuest;

static uint64_t guest_record_id(void) { return cfg.mode == MODE_HOST ? s_peerGuestId : cfg.guest_id; }   /* local: own id */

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

static void guest_capture(GuestPayloadV1 *g, uint8_t *actor)
{
    uint8_t *stats = *(uint8_t **)(actor + ACTOR_STATS), *skills = *(uint8_t **)(actor + ACTOR_SKILLS);
    uint8_t *inner = *(uint8_t **)(actor + ACTOR_INNER);
    memset(g, 0, sizeof *g);
    g->version = GUEST_PAYLOAD_VERSION;
    if (stats) { memcpy(g->stats_live, stats, 28); memcpy(g->record, stats + STATS_RECORD, 100); }
    if (skills) memcpy(g->skills, skills, 320);
    memcpy(g->held, actor + ACTOR_HELD_ITEM, 28);
    g->outfit = *(uint16_t *)(actor + ACTOR_OUTFIT);
    g->is_frey = (*(uint32_t *)(actor + ACTOR_CONTROL_FLAGS) & 0x8000000) == 0;
    if (inner) g->watering_can = inner[INNER_WATERING_CAN];
    if (inner && *(uint8_t **)(inner + INNER_EQUIP_PAGE) == s_pgEquip) {
        int i;
        for (i = 0; i < EQUIP_SLOTS; i++) memcpy(g->equip[i], s_pgEquip + 24 + SLOT_SIZE * i, ITEM_REC);
        for (i = 0; i < BAG_SLOTS; i++) memcpy(g->bag[i], s_pgBag + 24 + SLOT_SIZE * i, ITEM_REC);
        for (i = 0; i < RUNE_SLOTS; i++) memcpy(g->rune[i], s_pgRune + 24 + SLOT_SIZE * i, ITEM_REC);
        g->bag_slot_count = *(uint16_t *)(s_pgBag + 8);
    }
}

static void guest_apply(const GuestPayloadV1 *g, uint8_t *actor)
{
    uint8_t *stats = *(uint8_t **)(actor + ACTOR_STATS), *skills = *(uint8_t **)(actor + ACTOR_SKILLS);
    uint8_t *inner = *(uint8_t **)(actor + ACTOR_INNER);
    if (stats) memcpy(stats, g->stats_live, 28);   /* the record itself goes in through s_guestRecord */
    if (skills) memcpy(skills, g->skills, 320);
    memcpy(actor + ACTOR_HELD_ITEM, g->held, 28);
    *(uint16_t *)(actor + ACTOR_OUTFIT) = g->outfit;
    if (inner) inner[INNER_WATERING_CAN] = g->watering_can;
}

/* rf3BackupLoadJustInit(region) / rf3BackupContinueJustInit(region): remember which file is loaded
 * and read its sidecar (both PCs read the same file contents, so the result is deterministic). */
typedef uint64_t (__fastcall *RegionFn)(uint64_t region);
static void note_loaded_region(unsigned region)
{
    char path[MAX_PATH];
    uint32_t len = 0;
    int n = file_no_for_region(region);
    if (n < 0) return;
    s_curSlotFile = n;
    s_havePendingGuest = 0;
    sidecar_path(path, sizeof path, n);
    if (cfg.mode != MODE_OFF && sidecar_load(path, guest_record_id(), (uint8_t *)&s_pendingGuest, sizeof s_pendingGuest, &len)
        && len == sizeof s_pendingGuest && s_pendingGuest.version == GUEST_PAYLOAD_VERSION) {
        s_havePendingGuest = 1;
        mp_log("tick %u: slot file %d: guest record loaded (level %u)", s_tick, n,
               (unsigned)*(uint16_t *)(s_pendingGuest.record + (STATS_LEVEL - STATS_RECORD)) + 1);
    } else {
        mp_log("tick %u: slot file %d: no guest record (fresh guest)", s_tick, n);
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

/* rf3BackupSaveInit(task, region): the save menu writing slot region-21. Write the sidecar for it. */
typedef void (__fastcall *SaveInitFn)(void *task, uint64_t region);
static void __fastcall save_init_hook(void *task, uint64_t region)
{
    char path[MAX_PATH];
    int n = file_no_for_region((unsigned)(uint16_t)region);
    ((SaveInitFn)RF4(RVA_rf3BackupSaveInit))(task, region);
    if (n < 0) return;
    s_curSlotFile = n;
    if (s_guestBody && guest_record_id()) {
        GuestPayloadV1 g;
        guest_capture(&g, (uint8_t *)s_guestBody);
        sidecar_path(path, sizeof path, n);
        mp_log("tick %u: saving guest record to slot file %d: %s", s_tick, n,
               sidecar_store(path, guest_record_id(), (const uint8_t *)&g, sizeof g) ? "ok" : "FAILED");
    }
}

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

    if (s_guestMenu == 2) return;   /* the guest body is in slot 0 while its menu is open */
    if (s_guestBody && p[1] != s_guestBody && p[2] != s_guestBody) s_guestBody = NULL;  /* destroyed */
    if (!s_worldLoaded) { s_arrived = 0; s_wasArriving = 0; return; }
    if (!s_arrived) {
        int arriving = (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_ARRIVING) != 0;
        if (arriving != s_wasArriving)
            mp_log("tick %u: arrival flag %d (gsf %08X)", s_tick, arriving, RF4V(uint32_t, RVA_g_globalGameStateFlags));
        if (s_wasArriving && !arriving) s_arrived = 1;
        s_wasArriving = arriving;
    }
    if (s_guestBody && in_field()) {
        /* leash: keep the guest within LEASH of the host, so the midpoint camera window (and its
         * actor culling, +-200 x +-120 units around the camera) always holds both players */
        uint8_t *gb = (uint8_t *)s_guestBody, *hb = (uint8_t *)p[0];
        int32_t *gx = (int32_t *)(gb + ACTOR_X), *gy = (int32_t *)(gb + ACTOR_Y);
        int32_t hx = *(int32_t *)(hb + ACTOR_X), hy = *(int32_t *)(hb + ACTOR_Y);
        if (*gx > hx + LEASH_X) *gx = hx + LEASH_X;
        if (*gx < hx - LEASH_X) *gx = hx - LEASH_X;
        if (*gy > hy + LEASH_Y) *gy = hy + LEASH_Y;
        if (*gy < hy - LEASH_Y) *gy = hy - LEASH_Y;
    }
    if (!cfg.spawn_guest || !s_arrived || s_guestBody || !in_field()) return;
    for (k = 1; k < 3; k++) if (!p[k]) { free = k; break; }
    if (free < 0) {
        static int warned;
        if (!warned++) mp_log("party slots 1 and 2 are both taken; guest body not spawned");
        return;
    }
    /* the guest's 100-byte record: from its sidecar, or (new guest) the host's */
    memcpy(s_guestRecord, s_havePendingGuest ? s_pendingGuest.record : (uint8_t *)RF4(RVA_g_playerEquipmentBonus), 100);
    s_guestRecordValid = 1;
    s_creatingGuest = 1;
    ((CreatePlayerFn)RF4(RVA_Player_CreatePlayerActorTask))(RF4V(void *, RVA_g_gameMainTask));
    s_creatingGuest = 0;
    g = (uint8_t *)p[free];
    host = (uint8_t *)p[0];
    if (!g) { mp_log("guest body: create failed (slot %d still empty)", free); return; }
    *(int32_t *)(g + ACTOR_X) = *(int32_t *)(host + ACTOR_X) + 0x8000;
    *(int32_t *)(g + ACTOR_Y) = *(int32_t *)(host + ACTOR_Y);
    s_guestBody = g;
    wrap_guest_pretick();
    build_guest_pages(g, s_havePendingGuest ? &s_pendingGuest : NULL);
    if (s_havePendingGuest) guest_apply(&s_pendingGuest, g);
    mp_log("tick %u: guest body spawned in slot %d%s", s_tick, free, s_havePendingGuest ? " (restored from sidecar)" : "");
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
            s_peerGuestId = p->guestId;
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
        PkHello hp = { { MAGIC, PK_HELLO }, PROTO, s_exeStamp, s_exeSize, 0 };
        hp.guestId = cfg.guest_id;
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
    strcpy(s_effStorage, s_realStorage);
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
    strcpy(s_effStorage, folder);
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

/* ------------------------------------------------------------------ camera */

/* Simulation camera: Camera_TickFrame commits its follow focus (host + lead) via
 * Camera_CommitTargetAndClampToBounds(state, focus). With a guest body in the field the focus becomes
 * the midpoint of that focus and the guest, on both PCs (it is simulation state). */
typedef uint64_t (__fastcall *CommitTargetFn)(void *state, const int32_t *focus);
static uint64_t __fastcall commit_target_hook(void *state, const int32_t *focus)
{
    if (s_state == S_RUNNING && s_guestBody && in_field()) {
        int32_t f[3];
        uint8_t *g = (uint8_t *)s_guestBody;
        f[0] = (int32_t)(((int64_t)focus[0] + *(int32_t *)(g + ACTOR_X)) / 2);
        f[1] = (int32_t)(((int64_t)focus[1] + *(int32_t *)(g + ACTOR_Y)) / 2);
        f[2] = focus[2];
        return ((CommitTargetFn)RF4(RVA_Camera_CommitTargetAndClampToBounds))(state, f);
    }
    return ((CommitTargetFn)RF4(RVA_Camera_CommitTargetAndClampToBounds))(state, focus);
}

/* The game stops its clock (calendar work +60 = 0) while a menu or an event is open. The view shift
 * only holds the field HUD in place, so it eases back to 0 whenever the clock is stopped. */
static int clock_running(void)
{
    uint8_t *cal = RF4V(uint8_t *, RVA_g_calendarTask), *w;
    if (!cal || !(w = *(uint8_t **)(cal + TASK_WORK_BUFFER))) return 0;
    return w[CALENDAR_RUNNING] != 0;
}

/* A menu or dialogue is up: game-state flag 0x800 (set while the field/bag menu is open), or the host
 * player's action flags carry one of the game's own input-lock bits (0x40108: menus, talk, events). */
static int overlay_open(void)
{
    uint8_t *h = (uint8_t *)party()[0], *hi;
    if (RF4V(uint32_t, RVA_g_globalGameStateFlags) & GSF_FIELD_MENU) return 1;
    if (!h || !(hi = *(uint8_t **)(h + ACTOR_INNER))) return 1;
    return (*(uint32_t *)(hi + INNER_ACTION_FLAGS) & 0x40108) != 0;
}

/* Per-PC view (render only): just before the top screen's view matrix is built from the 3D camera
 * (g_currentCameraSettings, eye floats at +468/+472, look-at vector *(cam+1024) +32/+36), shift eye
 * and look-at by this PC's player minus the simulation camera, clamped to the map bounds, eased;
 * build the matrix; restore the four floats. Nothing the simulation reads is changed. */
typedef void (__fastcall *BuildViewFn)(void *cam);
static uint8_t  s_origView[96];        /* cam+752..+847: view + inverse view, unshifted */
static uint8_t *s_frameCam;            /* set while this frame renders with a shifted view */
static float    s_frameShift[2];
static void __fastcall build_view_hook(void *cam)
{
    uint8_t *c = (uint8_t *)cam, *look, *me;
    uint8_t *st = (uint8_t *)RF4(RVA_CameraState);
    float saved[4], camc[2];
    int blocked = !clock_running() || overlay_open();
    int active = cfg.view_follow && s_state == S_RUNNING && s_guestBody && in_field() && c && !blocked;
    me = active ? (s_me ? (uint8_t *)s_guestBody : (uint8_t *)party()[0]) : NULL;
    camc[0] = (float)*(int32_t *)(st + CAM_POS) / 4096.0f;
    camc[1] = (float)*(int32_t *)(st + CAM_POS + 4) / 4096.0f;
    /* Ease the drawn CENTRE (absolute, world units), not the offset from the shared camera: that camera
     * follows the players' midpoint, so it moves whenever the other player moves; recomputing the offset
     * from it every frame keeps this PC's view still unless its own player moves. */
    if (me) {
        int32_t x = *(int32_t *)(me + ACTOR_X), y = *(int32_t *)(me + ACTOR_Y);
        if (*(uint32_t *)st & 1) {     /* clamp like the game clamps its own target */
            int32_t x0 = *(int32_t *)(st + CAM_BOUNDS_MIN), y0 = *(int32_t *)(st + CAM_BOUNDS_MIN + 4);
            int32_t x1 = *(int32_t *)(st + CAM_BOUNDS_MAX), y1 = *(int32_t *)(st + CAM_BOUNDS_MAX + 4);
            if (x < x0) x = x0; if (x > x1) x = x1;
            if (y < y0) y = y0; if (y > y1) y = y1;
        }
        if (!s_viewCentreValid) { s_viewCentre[0] = camc[0]; s_viewCentre[1] = camc[1]; s_viewCentreValid = 1; }
        s_viewCentre[0] += ((float)x / 4096.0f - s_viewCentre[0]) * 0.25f;
        s_viewCentre[1] += ((float)y / 4096.0f - s_viewCentre[1]) * 0.25f;
        s_viewOff[0] = s_viewCentre[0] - camc[0];
        s_viewOff[1] = s_viewCentre[1] - camc[1];
    } else {                            /* menus / dialogue / no guest: draw the shared camera */
        s_viewOff[0] = s_viewOff[1] = 0;
        s_viewCentre[0] = camc[0]; s_viewCentre[1] = camc[1];
        s_viewCentreValid = !blocked;
    }
    if (!c || (s_viewOff[0] * s_viewOff[0] + s_viewOff[1] * s_viewOff[1]) < 0.01f) {
        ((BuildViewFn)RF4(RVA_Camera_BuildViewMatrices))(cam);
        return;
    }
    /* unshifted matrices first (kept to restore after the frame), then the shifted ones */
    ((BuildViewFn)RF4(RVA_Camera_BuildViewMatrices))(cam);
    memcpy(s_origView, c + CAM3D_VIEW_MATS, sizeof s_origView);
    look = *(uint8_t **)(c + CAM3D_LOOKAT_PTR);
    saved[0] = *(float *)(c + CAM3D_EYE); saved[1] = *(float *)(c + CAM3D_EYE + 4);
    *(float *)(c + CAM3D_EYE) += s_viewOff[0]; *(float *)(c + CAM3D_EYE + 4) += s_viewOff[1];
    if (look) {
        saved[2] = *(float *)(look + LOOKAT_POS); saved[3] = *(float *)(look + LOOKAT_POS + 4);
        *(float *)(look + LOOKAT_POS) += s_viewOff[0]; *(float *)(look + LOOKAT_POS + 4) += s_viewOff[1];
    }
    ((BuildViewFn)RF4(RVA_Camera_BuildViewMatrices))(cam);
    *(float *)(c + CAM3D_EYE) = saved[0]; *(float *)(c + CAM3D_EYE + 4) = saved[1];
    if (look) { *(float *)(look + LOOKAT_POS) = saved[2]; *(float *)(look + LOOKAT_POS + 4) = saved[3]; }
    s_frameCam = c;
    s_frameShift[0] = s_viewOff[0];
    s_frameShift[1] = s_viewOff[1];
}

/* The HUD (field HUD, minimap, bottom HUD) is drawn through the same camera, so a shifted view would
 * slide it. Around the render pass (call at +0x89732), every HUD sprite is moved by the same offset
 * (sprite +80/+84, the position added to its vertices at draw time) and moved back afterwards; then
 * the original view matrices are restored, so the next tick sees nothing changed.
 * HUD sprite = work_buffer+8 of a task below a HUD root, accepted only if it is a type-2 node in the
 * shape draw list (g_shapeDrawList_tail, linked through +24), so nothing else is ever written. */
#define MAX_SHAPES 2048
#define MAX_HUD    512
static void *s_shapeSet[MAX_SHAPES];
static int    s_shapeCount;
static uint8_t *s_hudSprites[MAX_HUD];
static int    s_hudCount;

static int shape_known(void *p)
{
    int i;
    for (i = 0; i < s_shapeCount; i++) if (s_shapeSet[i] == p) return 1;
    return 0;
}

static void collect_hud_under(uint8_t *task, int depth)
{
    uint8_t *first, *ch;
    int guard = 0;
    if (!task || depth > 6) return;
    first = *(uint8_t **)(task + TASK_FIRST_CHILD);
    for (ch = first; ch && guard < 256; guard++) {
        uint8_t *w = *(uint8_t **)(ch + TASK_WORK_BUFFER);
        if (w && s_hudCount < MAX_HUD) {
            void *sp = *(void **)(w + 8);
            if (sp && shape_known(sp)) s_hudSprites[s_hudCount++] = (uint8_t *)sp;
        }
        collect_hud_under(ch, depth + 1);
        ch = *(uint8_t **)(ch + TASK_CHILD_NEXT);
        if (ch == first) break;
    }
}

typedef void (__fastcall *PtrFn)(void *);
static void __fastcall render_pass_hook(void *obj)
{
    int i;
    if (!s_frameCam) { ((PtrFn)RF4(RVA_RenderPass))(obj); return; }
    s_hudCount = 0;
    __try {
        uint8_t *n;
        static const uint32_t roots[] = { RVA_g_fMenuTask, RVA_g_minimapTask, RVA_g_bottomHudTask };
        s_shapeCount = 0;
        for (n = RF4V(uint8_t *, RVA_g_shapeDrawList_tail); n && s_shapeCount < MAX_SHAPES; n = *(uint8_t **)(n + 24))
            if (*(uint32_t *)n == 2) s_shapeSet[s_shapeCount++] = n;
        for (i = 0; i < 3; i++) collect_hud_under(RF4V(uint8_t *, roots[i]), 0);
        for (i = 0; i < s_hudCount; i++) {
            *(float *)(s_hudSprites[i] + SPRITE_POS) += s_frameShift[0];
            *(float *)(s_hudSprites[i] + SPRITE_POS + 4) += s_frameShift[1];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s_hudCount = 0;
    }
    {
        static int lastCount = -1;
        if (s_hudCount != lastCount) { mp_log("view shift: %d HUD sprites held in place (%d shapes)", s_hudCount, s_shapeCount); lastCount = s_hudCount; }
    }
    ((PtrFn)RF4(RVA_RenderPass))(obj);
    for (i = 0; i < s_hudCount; i++) {
        *(float *)(s_hudSprites[i] + SPRITE_POS) -= s_frameShift[0];
        *(float *)(s_hudSprites[i] + SPRITE_POS + 4) -= s_frameShift[1];
    }
    memcpy(s_frameCam + CAM3D_VIEW_MATS, s_origView, sizeof s_origView);
    s_frameCam = NULL;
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

/* ------------------------------------------------------------------ guest menus (DESIGN.md section 6) */

/* The bag/camp menu is a scene transition (Trigger_ScriptAction_30): the world pauses (task-pool
 * priority class < 4 stops ticking) and the menu reads "the player" from g_playerActor[0], the three
 * page pointers in *g_itemDatabase, and its input from the global held word. When the guest presses
 * the bag button, the menu is opened for the guest's body; when its transition spawns, slot 0 and the
 * item pages are swapped to the guest's, and the guest's input drives the global pad block. The swap is
 * undone after the return fix-up (Game_OnReturnFromCutsceneOrLoad_RelinkAndDispatch), which applies
 * equipment changes to slot 0 - the guest. All of it runs in the lockstep tick, identically on both PCs. */
static int  s_guestMenuSlot;      /* party slot the guest body occupied */
static void *s_hostPages[3];
static uint32_t s_guestMenuTick;

static void guest_menu_swap(int on)
{
    void **p = party(), **inn = (void **)RF4(RVA_g_partyInner), *t;
    uint8_t *db = RF4V(uint8_t *, RVA_g_itemDatabase);
    int k = s_guestMenuSlot;
    t = p[0]; p[0] = p[k]; p[k] = t;
    t = inn[0]; inn[0] = inn[k]; inn[k] = t;
    {   /* the global player record follows slot 0: swap it with the guest's (symmetric) */
        uint8_t tmp[100], *glob = (uint8_t *)RF4(RVA_g_playerEquipmentBonus);
        memcpy(tmp, glob, 100); memcpy(glob, s_guestRecord, 100); memcpy(s_guestRecord, tmp, 100);
    }
    if (db) {
        if (on) {
            s_hostPages[0] = *(void **)(db + 0x00); s_hostPages[1] = *(void **)(db + 0x08); s_hostPages[2] = *(void **)(db + 0x10);
            *(void **)(db + 0x00) = s_pgEquip; *(void **)(db + 0x08) = s_pgBag; *(void **)(db + 0x10) = s_pgRune;
        } else {
            *(void **)(db + 0x00) = s_hostPages[0]; *(void **)(db + 0x08) = s_hostPages[1]; *(void **)(db + 0x10) = s_hostPages[2];
        }
    }
}

/* Inside the lockstep tick: the guest pressed the bag button (pressed bit 0x2000 in its pad block). */
static void maybe_open_guest_menu(const uint8_t *p0, const uint8_t *p1)
{
    uint8_t *g = (uint8_t *)s_guestBody, *gi;
    int k;
    if (s_guestMenu == 1 && s_tick - s_guestMenuTick > 120) {   /* the transition never came */
        mp_log("tick %u: guest menu did not open; cancelled", s_tick);
        s_guestMenu = 0;
    }
    if (s_guestMenu || !g || !in_field() || overlay_open() || guest_world_guest_is_down()) return;
    if (!(*(const uint32_t *)(p1 + PAD_PRESSED_HI) & BTN_BAG)) return;
    if (*(const uint32_t *)(p0 + PAD_PRESSED_HI) & (BTN_BAG | BTN_JOURNAL)) return;   /* host opens one this tick */
    gi = *(uint8_t **)(g + ACTOR_INNER);
    if (!gi || (*(uint32_t *)(gi + INNER_ACTION_FLAGS) & 0x40108)) return;
    for (k = 1; k < 3; k++) if (party()[k] == g) break;
    if (k == 3) return;
    s_guestMenuSlot = k;
    s_guestMenu = 1;
    s_guestMenuTick = s_tick;
    mp_log("tick %u: guest opens the bag menu", s_tick);
    ((OpenMenuFn)RF4(RVA_Player_OpenMenuByKind))(g, MENU_KIND_BAG);
}

typedef void *(__fastcall *TaskSpawnFn)(void *parent, void *init, uint64_t mode, uint64_t prio);
static void *__fastcall transition_spawn_hook(void *parent, void *init, uint64_t mode, uint64_t prio)
{
    if (s_guestMenu == 2 && init == RF4(RVA_Trigger_SaveMenu))
        mp_log("tick %u: save menu while the guest owns a menu (unexpected)", s_tick);
    if (s_guestMenu == 1 && init == RF4(RVA_Trigger_ScriptAction_30)) {
        guest_menu_swap(1);
        s_guestMenu = 2;
        mp_log("tick %u: guest menu: slot 0 and item pages now the guest's", s_tick);
    }
    return ((TaskSpawnFn)RF4(RVA_Task_Spawn))(parent, init, mode, prio);
}

typedef uint64_t (__fastcall *VoidRetFn)(void);
static uint64_t __fastcall menu_return_hook(void)
{
    uint64_t r = ((VoidRetFn)RF4(RVA_Game_OnReturnRelinkAndDispatch))();   /* applies equipment to slot 0 = guest */
    if (s_guestMenu == 2) {
        guest_menu_swap(0);
        s_guestMenu = 0;
        ((PreTickFn)RF4(RVA_Player_PostLoadRefreshEquippedSlots))(party()[0]);   /* host HUD icons + state */
        mp_log("tick %u: guest menu closed; host restored", s_tick);
    }
    return r;
}

/* ------------------------------------------------------------------ local test mode */

/* mode=local: one game, no network. The guest body is driven by a synthetic pad block: the stick
 * words the player pre-tick mirrors (+0xE98D58 x / +0xE98D5A y, i16, full deflection 145) come from
 * the numpad (8/2/4/6, when the window has focus) or, with RF4MP_LOCAL_WALK=1, from a fixed walk
 * pattern (right, left, down, up, 150 ticks each, starting when the body spawns). Buttons stay up. */
#define LOCAL_STICK 145
static uint32_t s_localSpawnTick;

static void local_guest_input(uint8_t *out)
{
    int x = 0, y = 0;
    memcpy(out, s_shadow, PAD_BLOCK_SIZE);           /* keeps device/pad-count words sane */
    memset(out + (0xE98D10 - RVA_PadBlock), 0, 0x0C); /* released / pressed / held edges */
    memset(out + (0xE98D38 - RVA_PadBlock), 0, 4);    /* high bits */
    memset(out + (0xE98D48 - RVA_PadBlock), 0, 0x14); /* key bits, analog bits, sticks */
    if (key_down(VK_NUMPAD6)) x += LOCAL_STICK;
    if (key_down(VK_NUMPAD4)) x -= LOCAL_STICK;
    if (key_down(VK_NUMPAD2)) y += LOCAL_STICK;
    if (key_down(VK_NUMPAD8)) y -= LOCAL_STICK;
    if (!x && !y && s_guestBody && getenv("RF4MP_LOCAL_WALK")) {
        uint32_t t = (s_tick - s_localSpawnTick) % 600;
        if (t < 150) x = LOCAL_STICK; else if (t < 300) x = -LOCAL_STICK;
        else if (t < 450) y = LOCAL_STICK; else y = -LOCAL_STICK;
    }
    *(int16_t *)(out + (0xE98D58 - RVA_PadBlock)) = (int16_t)x;
    *(int16_t *)(out + (0xE98D5A - RVA_PadBlock)) = (int16_t)y;
    {   /* numpad 0 = bag button; numpad . = cancel (held); RF4MP_LOCAL_MENU_AFTER_SPAWN scripts both */
        uint32_t held = 0, pressed = 0;
        static int prevKey;
        int key = key_down(VK_NUMPAD0) != 0;
        if (key && !prevKey) pressed |= BTN_BAG;
        prevKey = key;
        if (key_down(VK_DECIMAL)) held |= BTN_CANCEL;
        if (key_down(VK_NUMPAD5)) held |= BTN_CONFIRM;
        {
            static int prev5;
            int k5 = key_down(VK_NUMPAD5) != 0;
            if (k5 && !prev5) pressed |= BTN_CONFIRM;
            prev5 = k5;
        }
        if (getenv("RF4MP_LOCAL_MENU_AFTER_SPAWN") && s_guestBody) {   /* ticks after the guest body spawned */
            uint32_t at = s_localSpawnTick + (uint32_t)atoi(getenv("RF4MP_LOCAL_MENU_AFTER_SPAWN"));
            if (s_tick == at) pressed |= BTN_BAG;
            if (s_tick == at + 400 || s_tick == at + 460 || s_tick == at + 520) pressed |= BTN_CANCEL;
            if ((s_tick >= at + 400 && s_tick < at + 406) || (s_tick >= at + 460 && s_tick < at + 466)
                || (s_tick >= at + 520 && s_tick < at + 526)) held |= BTN_CANCEL;
        }
        *(uint32_t *)(out + PAD_HELD_LO) = held;
        *(uint32_t *)(out + PAD_PRESSED_HI) = pressed;
        *(uint32_t *)(out + PAD_ABSTRACT_HELD) = held;        /* the abstract button words, too */
        *(uint32_t *)(out + PAD_ABSTRACT_PRESSED) = pressed;
    }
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

    if (firstFrame) {
        firstFrame = 0;
        if (cfg.mode == MODE_LOCAL) { s_seed = RF4V(uint64_t, RVA_g_mmixRandomState); session_start(); }
        else first_frame_rendezvous();
    }
    if (cfg.mode == MODE_LOCAL) {   /* one game: the host plays from the keyboard/pad, the guest is synthetic */
        void *before = s_guestBody;
        if (getenv("RF4MP_TRACE_PAD")) {
            static uint32_t prevA, prevB;
            uint32_t a = *(uint32_t *)(pad + PAD_ABSTRACT_HELD), b = *(uint32_t *)(pad + PAD_HELD_LO);
            if (a != prevA || b != prevB)
                mp_log("  P%u held abstract %08X keybits %08X pressed %08X/%08X gsf %08X", s_tick, a, b,
                       *(uint32_t *)(pad + PAD_ABSTRACT_PRESSED), *(uint32_t *)(pad + PAD_PRESSED_HI),
                       RF4V(uint32_t, RVA_g_globalGameStateFlags));
            prevA = a; prevB = b;
        }
        local_guest_input(s_curP1);
        maybe_open_guest_menu(pad, s_curP1);
        if (s_guestMenu == 2) memcpy(pad, s_curP1, PAD_BLOCK_SIZE);   /* the guest drives its menu */
        if (guest_world_guest_owns_dialogue()) {
            memcpy(pad, s_curP1, PAD_BLOCK_SIZE);   /* the guest drives the dialogue and choice menus */
            guest_world_neutral_pad(s_curP1);       /* its body stands still meanwhile */
        }
        maybe_spawn_guest();
        if (s_guestBody && s_guestBody != before) s_localSpawnTick = s_tick;
        wrap_guest_pretick();
        guest_world_tick();
        guest_sleep_tick();
        if (s_guestBody && getenv("RF4MP_LOCAL_SAVE_AT_TICK") && s_tick == (uint32_t)atoi(getenv("RF4MP_LOCAL_SAVE_AT_TICK"))
            && s_curSlotFile > 0) {   /* test hook: the save path's capture + store, without the save menu */
            GuestPayloadV1 g;
            char path[MAX_PATH];
            guest_capture(&g, (uint8_t *)s_guestBody);
            sidecar_path(path, sizeof path, s_curSlotFile);
            mp_log("tick %u: test save of guest record to slot file %d: %s", s_tick, s_curSlotFile,
                   sidecar_store(path, guest_record_id(), (const uint8_t *)&g, sizeof g) ? "ok" : "FAILED");
        }
        if (getenv("RF4MP_TRACE") && s_guestBody && s_tick % 30 == 0) {
            uint8_t *g = (uint8_t *)s_guestBody, *h = (uint8_t *)party()[0], *st = (uint8_t *)RF4(RVA_CameraState);
            uint8_t *gs = *(uint8_t **)(g + ACTOR_STATS);
            {
                uint8_t *hi = *(uint8_t **)(h + ACTOR_INNER);
                mp_log("  F%u gsf %08X ctl %08X act %08X clock %d", s_tick, RF4V(uint32_t, RVA_g_globalGameStateFlags),
                       *(uint32_t *)(h + ACTOR_CONTROL_FLAGS), hi ? *(uint32_t *)(hi + INNER_ACTION_FLAGS) : 0, clock_running());
            }
            mp_log("  L%u hostrec %08X gweapon %u gbag0 %u | host %d,%d guest %d,%d cam %d,%d view %.1f,%.1f guest lvl %u hp %d", s_tick,
                   (uint32_t)fnv(0, RF4(RVA_g_playerEquipmentBonus), 100),
                   *(uint32_t *)(s_pgEquip + 24 + SLOT_SIZE * 1) & 0x7FF, *(uint32_t *)(s_pgBag + 24) & 0x7FF,
                   *(int32_t *)(h + ACTOR_X) >> 12, *(int32_t *)(h + ACTOR_Y) >> 12,
                   *(int32_t *)(g + ACTOR_X) >> 12, *(int32_t *)(g + ACTOR_Y) >> 12,
                   *(int32_t *)(st + CAM_POS) >> 12, *(int32_t *)(st + CAM_POS + 4) >> 12,
                   s_viewOff[0], s_viewOff[1],
                   gs ? (unsigned)*(uint16_t *)(gs + STATS_LEVEL) + 1 : 0, gs ? *(int32_t *)gs : -1);
        }
        s_tick++;
        return;
    }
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
    maybe_open_guest_menu(pad, s_curP1);
    if (s_guestMenu == 2) memcpy(pad, s_curP1, PAD_BLOCK_SIZE);   /* the guest drives its menu, on both PCs */
    if (guest_world_guest_owns_dialogue()) {
        memcpy(pad, s_curP1, PAD_BLOCK_SIZE);
        guest_world_neutral_pad(s_curP1);
    }

    maybe_spawn_guest();
    wrap_guest_pretick();
    guest_world_tick();
    guest_sleep_tick();

    send_inputs();
    if (s_tick % (getenv("RF4MP_TRACE") ? 120 : 3600) == 0)
        mp_log("tick %u: world %d arrived %d field %d gsf %08X scene %p map %p, party %p %p %p", s_tick,
               (int)s_worldLoaded, s_arrived, in_field(), RF4V(uint32_t, RVA_g_globalGameStateFlags),
               RF4V(void *, RVA_g_currentScene), RF4V(void *, RVA_g_currentMapTask),
               party()[0], party()[1], party()[2]);
    s_tick++;
}

/* ------------------------------------------------------------------ shared state for feature files (patch.h) */

int   mp_session_running(void) { return s_state == S_RUNNING; }
void *mp_guest_body(void)      { return s_guestMenu == 2 ? NULL : s_guestBody; }   /* NULL while the guest owns a menu */
int   mp_is_host(void)         { return cfg.mode != MODE_GUEST; }
uint32_t mp_tick(void)         { return s_tick; }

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
                 cfg.mode == MODE_HOST ? "host" : cfg.mode == MODE_GUEST ? "guest" : cfg.mode == MODE_LOCAL ? "local" : "solo");
        s_log = fopen(path, "w");
        snprintf(path, sizeof path, "%s\\rf4mp.ini", s_dir);
        fixes_apply(path);
    }
    if (cfg.mode == MODE_OFF) { mp_log("multiplayer off"); return; }
    nt = (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew);
    s_exeStamp = nt->FileHeader.TimeDateStamp;
    s_exeSize = nt->OptionalHeader.SizeOfImage;
    s_me = cfg.mode == MODE_GUEST ? 1 : 0;
    if (cfg.mode == MODE_LOCAL && getenv("RF4MP_VIEW") && !_stricmp(getenv("RF4MP_VIEW"), "guest")) s_me = 1;
    mp_log("rf4mp loaded: mode %s, exe %08X/%u", cfg.mode == MODE_HOST ? "host" : cfg.mode == MODE_GUEST ? "guest" : "local",
           s_exeStamp, s_exeSize);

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
    if (!hook_call(RVA_LoadJustInitCallSite, RVA_rf3BackupLoadJustInit, (void *)load_just_init_hook)
        || !hook_call(RVA_ContinueJustInitCallSite, RVA_rf3BackupContinueJustInit, (void *)continue_just_init_hook)
        || !hook_call(RVA_SaveInitCallSite, RVA_rf3BackupSaveInit, (void *)save_init_hook))
        mp_log("sidecar hooks failed; guest progress will not be saved");
    {
        static const uint32_t applySites[] = { 0x8402A, 0x888DA, 0xADEB7, 0x154C86 };
        static const uint32_t serSites[] = { 0x7D945, 0x7DA49, 0x7DB3F, 0x9EDEC, 0xA17E0, 0x15B288, 0x167D0D };
        int i, ok = 0;
        for (i = 0; i < 4; i++) ok += hook_call(applySites[i], RVA_Equipment_ApplyBonuses, (void *)apply_bonuses_hook);
        for (i = 0; i < 7; i++) ok += hook_call(serSites[i], RVA_Save_SerializePlayerEquipment, (void *)serialize_equipment_hook);
        if (ok != 11) mp_log("player-record hooks: only %d/11 (the guest may overwrite the host's HP/RP record)", ok);
    }
    guest_tools_install();
    guest_world_install();
    guest_sleep_install();
    if (!hook_call(RVA_TransitionSpawnCallSite, RVA_Task_Spawn, (void *)transition_spawn_hook)
        || !hook_call(RVA_MenuReturnCallSite, RVA_Game_OnReturnRelinkAndDispatch, (void *)menu_return_hook))
        mp_log("guest menu hooks failed; the guest cannot open menus");
    if (!hook_call(RVA_CommitTargetCallSite, RVA_Camera_CommitTargetAndClampToBounds, (void *)commit_target_hook)
        || !hook_call(RVA_BuildViewCallSite, RVA_Camera_BuildViewMatrices, (void *)build_view_hook)
        || !hook_call(RVA_RenderPassCallSite, RVA_RenderPass, (void *)render_pass_hook))
        mp_log("camera hooks failed; both screens follow the host");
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
