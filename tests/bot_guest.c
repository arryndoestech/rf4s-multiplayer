/* Headless test guest: joins a real host game without a second game instance (two RF4S instances
 * crash some VMs' graphics drivers).
 *
 *   bot_guest.exe <RF4S.exe path> <slot file> [host] [port] [seconds] [guest id]
 *
 * guest id: 16 hex digits, or "random" (the default): the player identity (mp.c guest_id). Two bots with
 * one id are one player to the host: the second replaces the first (duplicate-connection drop).
 * It joins with RF4S.exe's identity and the mod build of build\rf4mpdriver.dll (build\buildid.h;
 * BOT_BUILD=<hex id> joins as a different build, RF4MP_IGNORE_VERSION=1 sets the override flag),
 * receives the save folder, reports the slot as loaded, applies the host's full snapshot to a fake
 * memory image, and then:
 *   - echoes the host's player state back as its own, 48 units to the left times its player index
 *     (the host sees a puppet); other guests' states (relayed by the host) are logged once per player
 *     with the player number they carry, not echoed;
 *   - logs M_PEERLEFT (another guest left) and the host's disconnect reason;
 *   - after BOT_GOLD_AT seconds (default 15, 0 = never) adds 500 G through a wallet delta (the host's
 *     gold must rise by 500); a received delta that changes the gold logs "gold now N";
 *   - after BOT_BED_AT seconds (default 25, 0 = never) reports "in bed" (a host that is waiting in
 *     bed then sleeps); once the host's PF_NIGHT shows while it is in bed it runs its "night"
 *     (PF_NIGHT up) until the host's morning snapshot arrives, as a real guest does (mp.c nights);
 *   - logs every world delta it receives (region names and sizes), and every M_CHAT, M_EMOTE and
 *     changed M_NAME;
 *   - sends M_NAME (BOT_NAME, default "bot") at once and every 5 s, and M_VITALS every 500 ms (HP 180/200,
 *     RP 90/100, in the host's room), as mp.c's hud_frame does: the host's name tag and player list show it;
 *   - polls a command file (BOT_CMD, default bot_cmd.txt in the current folder; read, then deleted),
 *     one command per line:
 *       bed 1 | bed 0          report / stop reporting PF_IN_BED
 *       gold N                 add N G through a wallet delta
 *       dump F                 log field F's used crop tiles (slot, kind, x, y, raw words)
 *       tile F S W0 W1 W2      set the 12 saved bytes of tile S on field F (three hex u32 words)
 *       till F X Y             first free tile of field F becomes tilled soil (kind 88) at X, Y
 *       clear F S              empty tile S on field F
 *       ask P N                ask the host for a pool of N entries of pool P (0..8 crop field, 9 furniture
 *                              registry; world.h M_WALLOC); the grant is logged and kept
 *       give P                 give pool P back (WA_REQ with want 0)
 *       pools                  log the pools held
 *       ptill F X Y            till like a real guest: the lowest pooled tile of field F that is free here
 *                              (fallback: the last free tile, logged); then asks for a refill
 *       comp R C               stream a companion: char C (a monster) that is barn record R, standing 96
 *                              units left of the host (M_COMPANIONS every 66 ms); "comp off" stops
 *       saved                  send M_SAVED (as a guest's save menu does): the host shows a toast
 *       chat TEXT              send M_CHAT TEXT (at most 240 bytes; the host shows it and relays it)
 *       drop N                 the network goes dead both ways for N seconds (net_set_sim / net_set_nat_sim: a
 *                              Wi-Fi blip); the link stays up (net.c short drops) and resumes ("link back")
 *       emote N                send M_EMOTE icon N (emotes.c's list: 6 = !, 1 = heart, ...)
 *       quit
 *     Tile edits go out as a crop_tiles delta (docs/35 section 7 has the 12-byte layout).
 * BOT_RETRY=N: a host that is not up yet (a guest whose first join failed): up to N connects of 2 s each,
 * logged "connect attempt K: ...", as mp.c's join from the title retries. BOT_LINK_TIMEOUT=ms sets the
 * silence a link survives (mp.c [mp] link_timeout). A quiet link is logged "link quiet", then "link back". */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"
#include "state_sync.h"
#include "version.h"
#include "state_regions.h"
#include "proto.h"
#include "world.h"
#include "joinauth.h"   /* joinapprove: M_JOINAUTH (no password, no ticket: a host with a password refuses the bot) */
#include "chat.h"
#include "emotes.h"

#define IMAGE_BYTES (16u << 20)
/* crop tiles in the fake image: *(image + 0xE95D50) = map work, +72 + 8f = field f's 76 x 64 B tiles */
#define RVA_MAP_TILES 0xE95D50
#define FIELDS 9
#define FIELD_TILES 76
static uint8_t *s_tiles[FIELDS];
/* host-arbitrated pools (world.h) */
static uint8_t s_pool[WP_COUNT][WA_MAX];
static int     s_poolN[WP_COUNT];
static uint8_t s_poolSeq;
/* companion stream test */
static int      s_compOn, s_compRec, s_compChar;
static PuppetState s_hostSt;
static int      s_haveHostSt;
static int      s_me;
static char     s_name[24];
static char     s_names[4][24];   /* the other players' names as last logged */

static void logf_(const char *fmt, ...)
{
    va_list ap;
    printf("[%6lu] ", (unsigned long)(GetTickCount() % 1000000));
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static int ready(void *ctx) { (void)ctx; return 1; }

static void send_delta(const char *what)
{
    static uint8_t out[65536];
    int n;
    out[0] = M_DELTA;
    n = ss_collect(out + 1, sizeof out - 1);
    logf_("sent %s (%d B delta)", what, n);
    if (n > 0) net_send(0, 1, out, n + 1);
}

static void dump_field(int f)
{
    int t, n = 0;
    if (f < 0 || f >= FIELDS) return;
    for (t = 0; t < FIELD_TILES; t++) {
        uint32_t *w = (uint32_t *)(s_tiles[f] + 64 * t);
        if (!(w[0] & 0x7F)) continue;
        n++;
        logf_("field %d tile %2d: kind %3u x %4u y %4u  %08X %08X %08X", f, t, w[0] & 0x7F,
              w[2] >> 8 & 0x7FF, w[2] >> 19 & 0x3FF, w[0], w[1], w[2]);
    }
    logf_("field %d: %d tiles used", f, n);
}

static void send_ask(int p, int want)
{
    MsgWorldAlloc m;
    memset(&m, 0, sizeof m);
    m.type = M_WALLOC; m.op = WA_REQ; m.seq = ++s_poolSeq; m.pool = (uint8_t)p; m.want = (uint8_t)want;
    m.n = (uint8_t)s_poolN[p];
    memcpy(m.idx, s_pool[p], (size_t)s_poolN[p]);
    net_send(0, 1, &m, sizeof m);
    logf_("ask: pool %d want %d (holding %d)", p, want, s_poolN[p]);
    if (!want) s_poolN[p] = 0;
}

static void log_pool(int p)
{
    char line[128] = "";
    int k;
    for (k = 0; k < s_poolN[p]; k++) sprintf(line + strlen(line), " %u", s_pool[p][k]);
    logf_("pool %d:%s (%d)", p, line, s_poolN[p]);
}

static void send_companion(int me)
{
    MsgCompanions m;
    static uint16_t seq;
    if (!s_compOn || !s_haveHostSt) return;
    memset(&m, 0, sizeof m);
    m.type = M_COMPANIONS; m.from = (uint8_t)me; m.seq = (seq += COMP_SEND_EVERY); m.map = s_hostSt.map;
    m.count = 1; m.version = COMP_VER;
    m.e[0].slot = CSLOT_PARTY1; m.e[0].gen = 1; m.e[0].char_id = (uint16_t)s_compChar;
    m.e[0].x = s_hostSt.x - (96 << 12); m.e[0].y = s_hostSt.y; m.e[0].z = s_hostSt.z; m.e[0].depth = s_hostSt.depth;
    m.e[0].facing = s_hostSt.facing;
    m.e[0].farm_slot_p1 = (uint8_t)(s_compRec + 1);
    net_send(0, 0, &m, COMP_MSG_HDR + (int)sizeof(CompState));
}

static void send_name(void)
{
    MsgName m;
    memset(&m, 0, sizeof m);
    m.type = M_NAME; m.from = (uint8_t)s_me;
    memcpy(m.name, s_name, sizeof m.name);
    net_send(0, 1, &m, sizeof m);
}

static void send_vitals(void)
{
    MsgVitals m;
    memset(&m, 0, sizeof m);
    m.type = M_VITALS; m.from = (uint8_t)s_me;
    m.room = s_haveHostSt ? s_hostSt.map : 0;
    m.hp = 180; m.hp_max = 200; m.rp = 90; m.rp_max = 100; m.in_field = 1;
    net_send(0, 0, &m, sizeof m);
}

static void send_chat(const char *t)
{
    uint8_t m[3 + CHAT_TEXT_BYTES];
    int n;
    while (*t == ' ') t++;
    n = (int)strcspn(t, "\r\n");
    if (n > CHAT_TEXT_BYTES - 1) n = CHAT_TEXT_BYTES - 1;
    if (n <= 0) return;
    m[0] = M_CHAT; m[1] = (uint8_t)s_me; m[2] = (uint8_t)n;
    memcpy(m + 3, t, n);
    net_send(0, 1, m, 3 + n);
    logf_("chat sent: %.*s", n, t);
}

/* Returns 0 to quit. */
static DWORD s_dropUntil;   /* "drop N": the network is dead until then */
static int run_command(char *line, int *bed, int wallet, uint8_t *image)
{
    char cmd[16] = "";
    int f = -1, a = -1, b = -1;
    unsigned w0, w1, w2;
    if (sscanf(line, "%15s", cmd) != 1) return 1;
    if (!strcmp(cmd, "quit")) return 0;
    if (!strcmp(cmd, "drop") && sscanf(line, "%*s %d", &a) == 1 && a > 0) {
        net_set_sim(100, 0, 0);
        net_set_nat_sim(NATSIM_RELAY_ONLY);   /* nothing arrives either */
        s_dropUntil = GetTickCount() + (DWORD)a * 1000;
        logf_("network dead for %d s", a);
        return 1;
    }
    if (!strcmp(cmd, "bed") && sscanf(line, "%*s %d", &a) == 1) { *bed = a != 0; logf_("bed %d", *bed); }
    else if (!strcmp(cmd, "saved")) { uint8_t t = M_SAVED; net_send(0, 1, &t, 1); logf_("M_SAVED sent"); }
    else if (!strcmp(cmd, "chat")) send_chat(strstr(line, "chat") + 4);
    else if (!strcmp(cmd, "emote") && sscanf(line, "%*s %d", &a) == 1 && a > 0 && a < 256) {
        uint8_t m[3];
        m[0] = M_EMOTE; m[1] = (uint8_t)s_me; m[2] = (uint8_t)a;
        net_send(0, 1, m, sizeof m);
        logf_("emote %d sent", a);
    }
    else if (!strcmp(cmd, "pvp") && s_haveHostSt) {   /* friendly fire: "my" puppet hits the host for <base> */
        static uint32_t serial;
        MsgPvpHit m;
        if (sscanf(line, "%*s %d", &a) != 1) a = 40;
        memset(&m, 0, sizeof m);
        m.type = M_PVP_HIT; m.from = (uint8_t)s_me; m.to = 0;
        m.h.victim = (uint8_t)s_me;   /* the host's puppet slot on a guest is the guest's own index (mp.c puppet_slot) */ m.h.version = PVP_VER; m.h.room = s_hostSt.map;
        m.h.att_x = s_hostSt.x - (48 << 12); m.h.att_y = s_hostSt.y;
        m.h.base_atk = a; m.h.kb_speed = 20480; m.h.kb_strength = 1; m.h.serial = ++serial;
        net_send(0, 1, &m, sizeof m);
        logf_("pvp hit %d sent (room %u)", a, s_hostSt.map);
    }
    else if (!strcmp(cmd, "gold") && sscanf(line, "%*s %d", &a) == 1 && wallet >= 0) {
        *(uint32_t *)(image + g_state_regions[wallet].base_rva) += (uint32_t)a;
        send_delta("gold");
    } else if (!strcmp(cmd, "dump") && sscanf(line, "%*s %d", &f) == 1) dump_field(f);
    else if (!strcmp(cmd, "tile") && sscanf(line, "%*s %d %d %x %x %x", &f, &a, &w0, &w1, &w2) == 5
             && f >= 0 && f < FIELDS && a >= 0 && a < FIELD_TILES) {
        uint32_t *w = (uint32_t *)(s_tiles[f] + 64 * a);
        w[0] = w0; w[1] = w1; w[2] = w2;
        send_delta("tile");
    } else if (!strcmp(cmd, "clear") && sscanf(line, "%*s %d %d", &f, &a) == 2 && f >= 0 && f < FIELDS && a >= 0 && a < FIELD_TILES) {
        memset(s_tiles[f] + 64 * a, 0, 12);
        send_delta("clear");
    } else if (!strcmp(cmd, "till") && sscanf(line, "%*s %d %d %d", &f, &a, &b) == 3 && f >= 0 && f < FIELDS) {
        int t;
        for (t = 0; t < FIELD_TILES && (s_tiles[f][64 * t] & 0x7F); t++) {}
        if (t == FIELD_TILES) logf_("field %d is full", f);
        else {
            uint32_t *w = (uint32_t *)(s_tiles[f] + 64 * t);
            w[0] = 88; w[1] = 0; w[2] = ((uint32_t)a & 0x7FF) << 8 | ((uint32_t)b & 0x3FF) << 19;
            logf_("till: field %d tile %d at %d,%d", f, t, a, b);
            send_delta("till");
        }
    } else if (!strcmp(cmd, "ask") && sscanf(line, "%*s %d %d", &f, &a) == 2 && f >= 0 && f < WP_COUNT && a >= 0 && a <= WA_MAX) {
        send_ask(f, a);
    } else if (!strcmp(cmd, "give") && sscanf(line, "%*s %d", &f) == 1 && f >= 0 && f < WP_COUNT) {
        send_ask(f, 0);
    } else if (!strcmp(cmd, "pools")) {
        for (f = 0; f < WP_COUNT; f++) if (s_poolN[f]) log_pool(f);
    } else if (!strcmp(cmd, "ptill") && sscanf(line, "%*s %d %d %d", &f, &a, &b) == 3 && f >= 0 && f < FIELDS) {
        int t = -1, k, best = -1;
        for (k = 0; k < s_poolN[f]; k++)
            if (!(s_tiles[f][64 * s_pool[f][k]] & 0x7F) && (best < 0 || s_pool[f][k] < s_pool[f][best])) best = k;
        if (best >= 0) {
            t = s_pool[f][best];
            memmove(s_pool[f] + best, s_pool[f] + best + 1, (size_t)(s_poolN[f] - best - 1));
            s_poolN[f]--;
        } else for (t = FIELD_TILES - 1; t >= 0 && (s_tiles[f][64 * t] & 0x7F); t--) {}
        if (t < 0) logf_("field %d is full", f);
        else {
            uint32_t *w = (uint32_t *)(s_tiles[f] + 64 * t);
            w[0] = 88; w[1] = 0; w[2] = ((uint32_t)a & 0x7FF) << 8 | ((uint32_t)b & 0x3FF) << 19;
            logf_("ptill: field %d tile %d at %d,%d (%s)", f, t, a, b, best >= 0 ? "host-reserved" : "fallback, no pool");
            send_delta("ptill");
            send_ask(f, 10);
        }
    } else if (!strcmp(cmd, "comp") && sscanf(line, "%*s %d %d", &a, &b) == 2) {
        s_compOn = 1; s_compRec = a; s_compChar = b;
        logf_("companion stream on: char %d = barn record %d", b, a);
    } else if (!strcmp(cmd, "comp")) {
        s_compOn = 0;
        logf_("companion stream off (the host's barn copy should come back)");
    } else logf_("unknown command: %s", line);
    return 1;
}

/* every 250 ms: run and delete the command file */
static int poll_commands(const char *path, int *bed, int wallet, uint8_t *image)
{
    static DWORD last;
    char line[256];
    FILE *f;
    int go = 1;
    if (GetTickCount() - last < 250) return 1;
    last = GetTickCount();
    if (!(f = fopen(path, "r"))) return 1;
    while (go && fgets(line, sizeof line, f)) go = run_command(line, bed, wallet, image);
    fclose(f);
    DeleteFileA(path);
    return go;
}

static int exe_identity(const char *path, uint32_t *stamp, uint32_t *size)
{
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), m;
    uint8_t *b;
    IMAGE_NT_HEADERS *nt;
    if (f == INVALID_HANDLE_VALUE) return 0;
    m = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
    b = m ? (uint8_t *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!b) return 0;
    nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    *stamp = nt->FileHeader.TimeDateStamp;
    *size = nt->OptionalHeader.SizeOfImage;
    UnmapViewOfFile(b); CloseHandle(m); CloseHandle(f);
    return 1;
}

static void describe_delta(const uint8_t *m, int len)
{
    /* header: u8 version, u8 kind, u32 ack; runs: u16 region, varint off, varint len, payload */
    int p = SS_HDR_BYTES;
    char line[512] = "";
    while (p + 2 < len) {
        int region = m[p] | m[p + 1] << 8, shift, rule;
        uint32_t off = 0, n = 0;
        p += 2;
        for (shift = 0; p < len; shift += 7) { off |= (uint32_t)(m[p] & 0x7F) << shift; if (!(m[p++] & 0x80)) break; }
        for (shift = 0; p < len; shift += 7) { n |= (uint32_t)(m[p] & 0x7F) << shift; if (!(m[p++] & 0x80)) break; }
        if (region >= STATE_REGION_COUNT) return;
        rule = g_state_regions[region].rule;
        if (strlen(line) < 400) sprintf(line + strlen(line), " %s+%u:%u", g_state_regions[region].name, off, n);
        p += (int)n * (rule == SS_BITS && m[1] == 0 ? 2 : 1);
    }
    logf_("delta %d B:%s", len, line);
}

static void bot_version_init(void)   /* the identity of build\rf4mpdriver.dll (the last build.bat run) */
{
    wchar_t dll[MAX_PATH], *slash;
    GetModuleFileNameW(NULL, dll, MAX_PATH - 20);
    dll[MAX_PATH - 21] = 0;
    if ((slash = wcsrchr(dll, L'\\'))) slash[1] = 0;
    wcscat(dll, L"rf4mpdriver.dll");
    version_init(NULL, dll);   /* the id comes from build\buildid.h; the DLL is hashed only without git */
}

int main(int argc, char **argv)
{
    JoinBlob b;
    JoinReply r;
    int rl = sizeof r, me, slot, port, secs, wallet = -1, i, sentGold = 0;
    int bed = 0, bedAt, night = 0, hostFlags = 0, goldAt;
    uint32_t lastGold = 0;
    DWORD seen[4] = { 0 };   /* when each player's state last arrived (0 = not yet, or gone) */
    const char *host, *cmdPath = getenv("BOT_CMD") ? getenv("BOT_CMD") : "bot_cmd.txt";
    uint8_t *image;
    DWORD start;
    MsgLoaded ml;
    if (argc < 3) { printf("usage: bot_guest <RF4S.exe> <slot file> [host] [port] [seconds] [guest id hex | random]\n"); return 2; }
    slot = atoi(argv[2]);
    host = argc > 3 ? argv[3] : "127.0.0.1";
    port = argc > 4 ? atoi(argv[4]) : 47774;
    secs = argc > 5 ? atoi(argv[5]) : 60;
    memset(&b, 0, sizeof b);
    b.proto = PROTO;
    if (argc > 6 && _stricmp(argv[6], "random")) b.guestId = _strtoui64(argv[6], NULL, 16);
    if (!b.guestId) {   /* random, like a first run of mp.c's load_config */
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        b.guestId = (((uint64_t)GetTickCount() << 32) ^ (uint64_t)q.QuadPart ^ ((uint64_t)GetCurrentProcessId() << 16)) | 1;
    }
    goldAt = getenv("BOT_GOLD_AT") ? atoi(getenv("BOT_GOLD_AT")) : 15;
    bot_version_init();
    b.build = getenv("BOT_BUILD") ? _strtoui64(getenv("BOT_BUILD"), NULL, 16) : version_id();
    memcpy(b.label, version_label(), sizeof b.label);
    b.flags = version_ignore() ? JF_IGNORE_VERSION : 0;
    strncpy(s_name, getenv("BOT_NAME") ? getenv("BOT_NAME") : "bot", sizeof s_name - 1);
    memcpy(b.name, s_name, sizeof b.name);
    if (!exe_identity(argv[1], &b.exeStamp, &b.exeSize)) { printf("cannot read %s\n", argv[1]); return 2; }
    bedAt = getenv("BOT_BED_AT") ? atoi(getenv("BOT_BED_AT")) : 25;
    image = (uint8_t *)VirtualAlloc(NULL, IMAGE_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    {   /* the crop tiles exist before the full snapshot arrives, so it fills them */
        uint8_t *work = (uint8_t *)calloc(1, 256);
        for (i = 0; i < FIELDS; i++) *(uint8_t **)(work + 72 + 8 * i) = s_tiles[i] = (uint8_t *)calloc(FIELD_TILES, 64);
        *(uint8_t **)(image + RVA_MAP_TILES) = work;
    }
    DeleteFileA(cmdPath);
    ss_init(0, image, NULL, 0, ready, NULL);
    for (i = 0; i < STATE_REGION_COUNT; i++) if (!strcmp(g_state_regions[i].name, "gold")) wallet = i;

    net_init(logf_);
    if (getenv("BOT_LINK_TIMEOUT")) net_set_timeout(atoi(getenv("BOT_LINK_TIMEOUT")));
    memset(&r, 0, sizeof r);
    if (getenv("BOT_RETRY")) {   /* the host is not up yet: try again, as a join from the title does */
        int k, tries = atoi(getenv("BOT_RETRY"));
        for (k = 1, i = NET_TIMEOUT; k <= tries; k++) {
            rl = sizeof r;
            memset(&r, 0, sizeof r);
            i = net_connect(host, (uint16_t)port, &b, sizeof b, 2000, &r, &rl);
            if (i == NET_OK) break;
            logf_("connect attempt %d: %s", k, i == NET_TIMEOUT ? "no answer" : "failed");
        }
    } else i = net_connect(host, (uint16_t)port, &b, sizeof b, 20000, &r, &rl);
    if (i != NET_OK || !r.accepted) { logf_("join failed (%d): %.64s", i, r.why); return 1; }
    s_me = me = r.you;
    logf_("joined as player %d (host build %.16s, id %016llX; mine %016llX; guest id %016llX)", me + 1, r.label,
          (unsigned long long)r.build, (unsigned long long)b.build, (unsigned long long)b.guestId);
    {   /* joinapprove: every guest answers the host's nonce at once; the host's prompt then decides (ask_join) */
        MsgJoinAuth ja;
        memset(&ja, 0, sizeof ja);
        ja.type = M_JOINAUTH;
        net_send(0, 1, &ja, sizeof ja);
    }
    send_name();
    ml.type = M_LOADED; ml.slotFile = (int16_t)slot;
    start = GetTickCount();
    for (;;) {
        NetEvent ev;
        DWORD t = GetTickCount() - start;
        if (t > (DWORD)secs * 1000) break;
        if (!net_poll(&ev)) {
            static int quiet;
            int q = net_quiet_ms(0);
            if (s_dropUntil && GetTickCount() >= s_dropUntil) { s_dropUntil = 0; net_set_sim(0, 0, 0); net_set_nat_sim(0); logf_("network back"); }
            if (!quiet && q >= 3000) { quiet = 1; logf_("link quiet (%d ms); still connected", q); }
            else if (quiet && q >= 0 && q < 1000) { quiet = 0; logf_("link back"); }
            for (i = 0; i < 4; i++)   /* a player whose states stopped (the host relays only synced players) */
                if (seen[i] && GetTickCount() - seen[i] > 3000) { seen[i] = 0; logf_("states from player %d stopped", i + 1); }
            if (!sentGold && goldAt > 0 && t > (DWORD)goldAt * 1000 && wallet >= 0) {
                *(uint32_t *)(image + g_state_regions[wallet].base_rva) += 500;
                sentGold = 1;
                send_delta("+500 G; host gold should rise");
            }
            if (bedAt > 0 && t > (DWORD)bedAt * 1000) { bedAt = 0; bed = 1; logf_("bed 1 (BOT_BED_AT)"); }
            if (!poll_commands(cmdPath, &bed, wallet, image)) break;
            {
                static DWORD lastComp;
                static DWORD lastName, lastVitals;
                if (GetTickCount() - lastComp >= 66) { lastComp = GetTickCount(); send_companion(me); }
                if (GetTickCount() - lastName >= 5000) { lastName = GetTickCount(); send_name(); }
                if (GetTickCount() - lastVitals >= 500) { lastVitals = GetTickCount(); send_vitals(); }
            }
            Sleep(2);
            continue;
        }
        if (ev.type == NET_EV_DISCONNECT) { logf_("host left (reason %d)", ev.code); break; }
        if (ev.type != NET_EV_MSG || ev.len < 1) { net_free(ev.data); continue; }
        switch (ev.data[0]) {
        case M_SAVES:
            logf_("save folder: %d bytes, %u files; reporting slot file %d loaded", ev.len, *(uint32_t *)(ev.data + 1), slot);
            net_send(0, 1, &ml, sizeof ml);
            break;
        case M_FULL:
            i = ss_apply_full(ev.data + sizeof(MsgFull), ev.len - (int)sizeof(MsgFull));
            logf_("full snapshot %d bytes (apply %d), night %u; host gold %u", ev.len, i,
                  ((MsgFull *)ev.data)->night, wallet >= 0 ? *(uint32_t *)(image + g_state_regions[wallet].base_rva) : 0);
            if (wallet >= 0) lastGold = *(uint32_t *)(image + g_state_regions[wallet].base_rva);
            if (night) { night = 0; bed = 0; logf_("the host's morning arrived (night %u); out of bed", ((MsgFull *)ev.data)->night); }
            break;
        case M_DELTA:
            describe_delta(ev.data + 1, ev.len - 1);
            ss_apply(ev.data + 1, ev.len - 1, 1);
            if (wallet >= 0 && *(uint32_t *)(image + g_state_regions[wallet].base_rva) != lastGold) {
                lastGold = *(uint32_t *)(image + g_state_regions[wallet].base_rva);
                logf_("gold now %u", lastGold);
            }
            break;
        case M_PEERLEFT:
            if (ev.len >= (int)sizeof(MsgPeerLeft))
                logf_("player %d left the session (reason %d)", ((MsgPeerLeft *)ev.data)->player + 1, ((MsgPeerLeft *)ev.data)->reason);
            break;
        case M_PVP_RESULT:
            if (ev.len >= (int)sizeof(MsgPvpResult)) {
                MsgPvpResult *m = (MsgPvpResult *)ev.data;
                logf_("pvp result: flags %02X damage %d serial %u", m->r.flags, m->r.damage, m->r.serial);
            }
            break;
        case M_PLAYER:
            if (ev.len >= (int)sizeof(MsgPlayer)) {
                MsgPlayer *m = (MsgPlayer *)ev.data;
                if (m->from >= 4 || m->from == me) { logf_("state with player number %d (mine is %d): bad relay", m->from + 1, me + 1); break; }
                if (!seen[m->from]) logf_("states from player %d (room %u, x %d)", m->from + 1, m->st.map, m->st.x >> 12);
                seen[m->from] = GetTickCount();
                if (m->from != 0) break;   /* another guest, relayed: shown, not echoed */
                if ((m->flags ^ hostFlags) & (PF_IN_BED | PF_NIGHT))
                    logf_("host flags %02X -> %02X", hostFlags, m->flags);
                hostFlags = m->flags;
                s_hostSt = m->st; s_haveHostSt = 1;
                if (bed && !night && (hostFlags & PF_NIGHT)) { night = 1; logf_("the host's night started; sleeping (PF_NIGHT)"); }
                m->from = (uint8_t)me;
                m->st.x -= (48 << 12) * me;   /* each bot its own spot */
                m->flags = (uint8_t)(PF_IN_WORLD | (bed ? PF_IN_BED : 0) | (night ? PF_NIGHT : 0));
                net_send(0, 0, m, sizeof *m);
            }
            break;
        case M_OPTIONS:
            logf_("host options: %08X", ev.len >= 5 ? *(uint32_t *)(ev.data + 1) : 0);
            break;
        case M_WALLOC:
            if (ev.len >= (int)sizeof(MsgWorldAlloc) && ((MsgWorldAlloc *)ev.data)->op == WA_GRANT) {
                MsgWorldAlloc *m = (MsgWorldAlloc *)ev.data;
                if (m->pool < WP_COUNT && m->n <= WA_MAX) {
                    s_poolN[m->pool] = m->n;
                    memcpy(s_pool[m->pool], m->idx, m->n);
                    logf_("grant (seq %u):", m->seq);
                    log_pool(m->pool);
                }
            }
            break;
        case M_TEXT:
            logf_("host says: %.*s", ev.len - 1, (const char *)ev.data + 1);
            break;
        case M_CHAT:
            if (ev.len >= 3 && ev.len >= 3 + ev.data[2])
                logf_("chat from player %d: %.*s", ev.data[1] + 1, ev.data[2], (const char *)ev.data + 3);
            break;
        case M_EMOTE:
            if (ev.len >= 3) logf_("emote from player %d: icon %u", ev.data[1] + 1, ev.data[2]);
            break;
        case M_NAME:
            if (ev.len >= (int)sizeof(MsgName) && ((MsgName *)ev.data)->from < 4) {
                MsgName *m = (MsgName *)ev.data;
                m->name[sizeof m->name - 1] = 0;
                if (strcmp(s_names[m->from], m->name)) {
                    memcpy(s_names[m->from], m->name, sizeof m->name);
                    logf_("player %d is named %s", m->from + 1, m->name);
                }
            }
            break;
        }
        net_free(ev.data);
    }
    logf_("done");
    net_shutdown();
    return 0;
}
