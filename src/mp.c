/* RF4S online multiplayer: deterministic input lockstep.
 * See DESIGN.md. Every RF4S.exe address lives in rf4s.h and is documented in DESIGN.md section 8. */
#define WIN32_LEAN_AND_MEAN
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "rf4s.h"

#pragma comment(lib, "ws2_32.lib")

uint8_t *g_base;

/* ------------------------------------------------------------------ log / config */

static FILE *s_log;
static char  s_dir[MAX_PATH];

static void mp_log(const char *fmt, ...)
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
} cfg;

static void load_config(void)
{
    char ini[MAX_PATH], buf[64];
    snprintf(ini, sizeof ini, "%s\\rf4mp.ini", s_dir);
    GetPrivateProfileStringA("mp", "mode", "off", buf, sizeof buf, ini);
    cfg.mode = !_stricmp(buf, "host") ? MODE_HOST : !_stricmp(buf, "guest") ? MODE_GUEST : MODE_OFF;
    GetPrivateProfileStringA("mp", "host", "127.0.0.1", cfg.host, sizeof cfg.host, ini);
    cfg.port        = GetPrivateProfileIntA("mp", "port", 47774, ini);
    cfg.delay       = GetPrivateProfileIntA("mp", "input_delay", 3, ini);
    cfg.spawn_guest = GetPrivateProfileIntA("mp", "spawn_guest_body", 1, ini);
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

/* jmp [rip+0] ; dq dest */
static uint8_t *make_thunk(void *dest)
{
    uint8_t *t = s_thunks + s_thunkUsed;
    t[0] = 0xFF; t[1] = 0x25; *(uint32_t *)(t + 2) = 0;
    *(uint64_t *)(t + 6) = (uint64_t)dest;
    s_thunkUsed += 16;
    return t;
}

/* Redirect an E8 rel32 call. Refuses if the site does not call `expected`. */
static int hook_call(uint32_t siteRva, uint32_t expectedRva, void *dest)
{
    uint8_t *site = g_base + siteRva, *thunk;
    int32_t rel;
    DWORD old;
    if (site[0] != 0xE8) { mp_log("hook %X: not a call (%02X)", siteRva, site[0]); return 0; }
    rel = *(int32_t *)(site + 1);
    if (site + 5 + rel != g_base + expectedRva) {
        mp_log("hook %X: calls +%llX, expected +%X", siteRva,
               (unsigned long long)(site + 5 + rel - g_base), expectedRva);
        return 0;
    }
    thunk = make_thunk(dest);
    VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int32_t *)(site + 1) = (int32_t)(thunk - (site + 5));
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return 1;
}

/* ------------------------------------------------------------------ net protocol */

#define MAGIC      0x4D344652u   /* 'RF4M' */
#define PROTO      1
#define RING       256
#define MAX_REDUND 6

enum { PK_HELLO = 1, PK_WELCOME, PK_START, PK_INPUT, PK_BYE };
enum { S_IDLE, S_CONNECTING, S_CONNECTED, S_RUNNING };

#pragma pack(push, 1)
typedef struct { uint32_t magic; uint8_t type; } PkHdr;
typedef struct { PkHdr h; uint32_t proto, exeStamp, exeSize; } PkHello;
typedef struct { PkHdr h; uint32_t proto; uint8_t accepted; } PkWelcome;
typedef struct { PkHdr h; uint64_t rng; } PkStart;
typedef struct { PkHdr h; uint32_t ackTick, hashTick; uint64_t hash; uint32_t firstTick; uint8_t count; } PkInput;
#pragma pack(pop)

static SOCKET      s_sock = INVALID_SOCKET;
static SOCKADDR_IN s_peer;
static int         s_havePeer;
static int         s_state;
static int         s_me;               /* 0 host, 1 guest */
static uint32_t    s_exeStamp, s_exeSize;
static DWORD       s_lastHello;

/* lockstep */
static uint8_t  s_in[2][RING][PAD_BLOCK_SIZE];
static uint32_t s_inTick[2][RING];
static uint8_t  s_inHave[2][RING];
static uint32_t s_tick;                /* session tick about to be simulated */
static uint32_t s_localTop;            /* highest tick we have produced local input for */
static uint32_t s_peerAck;             /* peer has all our input through this tick (+1 = none yet) */
static int      s_peerAckValid;
static uint8_t  s_shadow[PAD_BLOCK_SIZE];  /* this PC's own pad history (keeps edge detection local) */
static int      s_shadowValid;
static uint8_t  s_curP1[PAD_BLOCK_SIZE];   /* guest input for the tick being simulated */
static uint64_t s_startRng;                /* g_mmixRandomState at session start */
static DWORD    s_startResend;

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

static int net_open(void)
{
    WSADATA w;
    SOCKADDR_IN a;
    u_long nb = 1;
    if (WSAStartup(MAKEWORD(2, 2), &w)) { mp_log("WSAStartup failed"); return 0; }
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_sock == INVALID_SOCKET) { mp_log("socket failed %d", WSAGetLastError()); return 0; }
    ioctlsocket(s_sock, FIONBIO, &nb);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)(cfg.mode == MODE_HOST ? cfg.port : 0));
    if (bind(s_sock, (SOCKADDR *)&a, sizeof a)) { mp_log("bind failed %d", WSAGetLastError()); return 0; }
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
        mp_log("guest: connecting to %s:%d", cfg.host, cfg.port);
    } else {
        s_state = S_IDLE;
        mp_log("host: listening on UDP %d", cfg.port);
    }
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
            if (fl) h = fnv(h, fl, GAMEFLAGS_BYTES);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        h ^= 0xDEAD;
    }
    return h;
}

/* ------------------------------------------------------------------ guest body */

static PreTickFn s_origPreTick;

/* Replaces Task_t+0x30 for player actors in slot >= 1: feeds that body its own player's input. */
static void __fastcall guest_pretick(void *actor)
{
    uint8_t *inner = *(uint8_t **)((uint8_t *)actor + ACTOR_INNER);
    if (s_state == S_RUNNING && inner && *(uint32_t *)(inner + INNER_SLOT_INDEX) == 1) {
        uint8_t saved[PAD_BLOCK_SIZE];
        memcpy(saved, RF4(RVA_PadBlock), PAD_BLOCK_SIZE);
        memcpy(RF4(RVA_PadBlock), s_curP1, PAD_BLOCK_SIZE);
        s_origPreTick(actor);
        memcpy(RF4(RVA_PadBlock), saved, PAD_BLOCK_SIZE);
        return;
    }
    s_origPreTick(actor);
}

static void wrap_party_pretick(void)
{
    int k;
    for (k = 1; k < 3; k++) {
        uint8_t *a = (uint8_t *)party()[k], *task;
        if (!a) continue;
        task = *(uint8_t **)(a + ACTOR_TASK);
        if (task && *(void **)(task + TASK_HOOK_PRE_TICK) == (void *)s_origPreTick)
            *(void **)(task + TASK_HOOK_PRE_TICK) = (void *)guest_pretick;
    }
}

static void *s_guestBody;

static void maybe_spawn_guest(void)
{
    void **p = party();
    uint8_t *host, *g;
    if (!cfg.spawn_guest || !in_field()) return;
    if (p[1]) {
        if (p[1] != s_guestBody && !s_guestBody) {
            static int warned;
            if (!warned++) mp_log("party slot 1 is taken by a companion; guest body not spawned");
        }
        return;
    }
    s_guestBody = NULL;
    ((CreatePlayerFn)RF4(RVA_Player_CreatePlayerActorTask))(RF4V(void *, RVA_g_gameMainTask));
    g = (uint8_t *)p[1];
    host = (uint8_t *)p[0];
    if (!g) { mp_log("guest body: create failed (slot 1 still empty)"); return; }
    *(int32_t *)(g + ACTOR_X) = *(int32_t *)(host + ACTOR_X) + 0x8000;
    *(int32_t *)(g + ACTOR_Y) = *(int32_t *)(host + ACTOR_Y);
    s_guestBody = g;
    mp_log("tick %u: guest body spawned in slot 1", s_tick);
}

static void despawn_guest(void)
{
    uint8_t *task;
    if (!s_guestBody || party()[1] != s_guestBody) { s_guestBody = NULL; return; }
    task = *(uint8_t **)((uint8_t *)s_guestBody + ACTOR_TASK);
    if (task) *(uint32_t *)(task + TASK_FLAGS) |= 0x100;  /* kill; destructor clears the slot */
    s_guestBody = NULL;
    mp_log("guest body despawned");
}

/* ------------------------------------------------------------------ session */

static void session_start(uint64_t rng)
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
    s_startRng = rng;
    s_startResend = 0;
    RF4V(uint64_t, RVA_g_mmixRandomState) = rng;
    RF4V(uint8_t, RVA_g_asyncLoaderUseTimeBudget) = 0;
    s_state = S_RUNNING;
    mp_log("session started: rng %016llX delay %d, I am P%d", (unsigned long long)rng, cfg.delay, s_me);
}

static void session_end(const char *why)
{
    if (s_state == S_RUNNING) despawn_guest();
    s_state = cfg.mode == MODE_GUEST ? S_CONNECTING : S_IDLE;
    if (cfg.mode == MODE_HOST) s_havePeer = 0;
    mp_log("session ended: %s", why);
}

static void send_inputs(void)
{
    uint8_t buf[sizeof(PkInput) + MAX_REDUND * PAD_BLOCK_SIZE];
    PkInput *pk = (PkInput *)buf;
    uint32_t first = s_peerAckValid ? s_peerAck + 1 : 0, t;
    /* host keeps re-sending START (with the rng captured at start) until the guest acks any input */
    if (cfg.mode == MODE_HOST && !s_peerAckValid && GetTickCount() - s_startResend > 200) {
        PkStart st = { { MAGIC, PK_START }, s_startRng };
        net_send(&st, sizeof st);
        s_startResend = GetTickCount();
    }
    if (s_localTop + 1 - first > MAX_REDUND) first = s_localTop + 1 - MAX_REDUND;
    pk->h.magic = MAGIC; pk->h.type = PK_INPUT;
    pk->hashTick = s_lastHashTick; pk->hash = s_lastHash;
    /* ack: highest contiguous tick we hold from the peer */
    t = s_tick;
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

static void handle_packet(const uint8_t *buf, int n, SOCKADDR_IN *from)
{
    const PkHdr *h = (const PkHdr *)buf;
    if (n < (int)sizeof(PkHdr) || h->magic != MAGIC) return;
    if (s_havePeer && memcmp(&from->sin_addr, &s_peer.sin_addr, 4)) return;  /* not our peer */

    switch (h->type) {
    case PK_HELLO:
        if (cfg.mode == MODE_HOST && n >= (int)sizeof(PkHello) && s_state != S_RUNNING) {
            const PkHello *p = (const PkHello *)buf;
            PkWelcome w = { { MAGIC, PK_WELCOME }, PROTO, 0 };
            s_peer = *from; s_havePeer = 1;
            w.accepted = p->proto == PROTO && p->exeStamp == s_exeStamp && p->exeSize == s_exeSize;
            net_send(&w, sizeof w);
            if (w.accepted && s_state != S_CONNECTED) {
                s_state = S_CONNECTED;
                mp_log("guest connected from %s; press F9 on the title screen to start", inet_ntoa(from->sin_addr));
            } else if (!w.accepted) {
                mp_log("guest rejected: proto %u exe %08X/%u (mine %08X/%u)",
                       p->proto, p->exeStamp, p->exeSize, s_exeStamp, s_exeSize);
                s_havePeer = 0;
            }
        }
        break;
    case PK_WELCOME:
        if (cfg.mode == MODE_GUEST && s_state == S_CONNECTING && n >= (int)sizeof(PkWelcome)) {
            const PkWelcome *w = (const PkWelcome *)buf;
            if (w->accepted) { s_state = S_CONNECTED; mp_log("connected; waiting for the host to start"); }
            else mp_log("host rejected us (different game version or protocol)");
        }
        break;
    case PK_START:
        if (cfg.mode == MODE_GUEST && s_state == S_CONNECTED && n >= (int)sizeof(PkStart))
            session_start(((const PkStart *)buf)->rng);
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

static int key_pressed(int vk)
{
    static SHORT prev[256];
    SHORT now;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    now = pid == GetCurrentProcessId() ? GetAsyncKeyState(vk) : 0;
    if ((now & 0x8000) && !(prev[vk] & 0x8000)) { prev[vk] = now; return 1; }
    prev[vk] = now;
    return 0;
}

/* ------------------------------------------------------------------ the tick hook */

static InputTickFn s_origInputTick;
static int         s_netReady;

static void __fastcall tick_hook(void *block)
{
    uint8_t *pad = (uint8_t *)RF4(RVA_PadBlock);
    uint32_t slot;

    if (block) { s_origInputTick(block); return; }  /* explicit-block calls are not the frame poll */

    if (!s_netReady) { s_netReady = 1; if (!net_open()) cfg.mode = MODE_OFF; }
    if (cfg.mode == MODE_OFF) { s_origInputTick(block); return; }

    /* poll the local pad against this PC's own history, so edges stay local */
    if (s_shadowValid) memcpy(pad, s_shadow, PAD_BLOCK_SIZE);
    s_origInputTick(block);
    memcpy(s_shadow, pad, PAD_BLOCK_SIZE);
    s_shadowValid = 1;

    net_poll();

    if (cfg.mode == MODE_HOST && s_state == S_CONNECTED && key_pressed(VK_F9)) {
        session_start(RF4V(uint64_t, RVA_g_mmixRandomState));
        send_inputs();  /* also sends START */
    }
    if (s_state == S_RUNNING && key_pressed(VK_F10)) { send_simple(PK_BYE); session_end("F10"); }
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
            if (s_state != S_RUNNING) return;
            if (now - lastLog > 2000) { mp_log("tick %u: waiting for peer input...", s_tick); lastLog = now; }
            if (now - start > 30000) { send_simple(PK_BYE); session_end("peer timed out"); return; }
        }
    }

    /* desync hash of the state left by the previous tick */
    if (s_tick && s_tick % HASH_EVERY == 0) {
        int i = (s_tick / HASH_EVERY) % 16;
        s_hash[i] = state_hash(); s_hashTick[i] = s_tick;
        s_lastHash = s_hash[i]; s_lastHashTick = s_tick;
    }

    /* P0 drives the global block (menus, UI, host body); P1 goes to the guest body's pre-tick */
    memcpy(pad, s_in[0][slot], PAD_BLOCK_SIZE);
    memcpy(s_curP1, s_in[1][slot], PAD_BLOCK_SIZE);
    s_inHave[0][slot] = s_inHave[1][slot] = 0;

    maybe_spawn_guest();
    wrap_party_pretick();

    send_inputs();
    s_tick++;
}

/* ------------------------------------------------------------------ init */

void mp_init(void)
{
    IMAGE_NT_HEADERS *nt;
    char *slash;
    g_base = (uint8_t *)GetModuleHandleA(NULL);
    GetModuleFileNameA(NULL, s_dir, sizeof s_dir);
    if ((slash = strrchr(s_dir, '\\'))) *slash = 0;
    load_config();
    if (cfg.mode == MODE_OFF) return;
    {
        char path[MAX_PATH];
        snprintf(path, sizeof path, "%s\\rf4mp.log", s_dir);
        s_log = fopen(path, "w");
    }
    nt = (IMAGE_NT_HEADERS *)(g_base + ((IMAGE_DOS_HEADER *)g_base)->e_lfanew);
    s_exeStamp = nt->FileHeader.TimeDateStamp;
    s_exeSize = nt->OptionalHeader.SizeOfImage;
    s_me = cfg.mode == MODE_GUEST ? 1 : 0;
    mp_log("rf4mp loaded: mode %s, exe %08X/%u", cfg.mode == MODE_HOST ? "host" : "guest", s_exeStamp, s_exeSize);

    s_origInputTick = (InputTickFn)RF4(RVA_Input_TickPadStickPointerAndMotion);
    s_origPreTick = (PreTickFn)RF4(RVA_Player_PreTick);
    s_thunks = alloc_near(g_base);
    if (!s_thunks) { mp_log("no thunk page near the image; disabled"); cfg.mode = MODE_OFF; return; }
    if (!hook_call(RVA_TickCallSite, RVA_Input_TickPadStickPointerAndMotion, (void *)tick_hook)) {
        mp_log("tick hook failed (unknown RF4S.exe version?); disabled");
        cfg.mode = MODE_OFF;
        return;
    }
    mp_log("tick hook installed at +%X", RVA_TickCallSite);
}

void mp_shutdown(void)
{
    if (s_state == S_RUNNING || s_state == S_CONNECTED) send_simple(PK_BYE);
    if (s_log) { mp_log("unloaded"); fclose(s_log); s_log = NULL; }
}
