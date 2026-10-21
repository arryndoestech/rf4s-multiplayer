/* Headless test host: lets the real game run as a GUEST without a second game instance (two RF4S
 * instances crash some VMs' graphics drivers). Used to test quick join (DESIGN.md section 3).
 *
 *   bot_host.exe <RF4S.exe path> <save folder> [slot file] [port] [seconds]
 *
 * It accepts the guest with RF4S.exe's identity and the mod build of build\rf4mpdriver.dll (the
 * version check of a real host; RF4MP_IGNORE_VERSION=1 lets a different build through), then sends
 * what a real host sends on connect: M_OPTIONS (BOT_OPTIONS hex, default 0xB0B = a real host's
 * defaults, options.c: shared gold, materials, supplies and bin, sleep together, solid players; friendly
 * fire and killer loot off), an empty M_SHARELIST, M_SAVES (the
 * save folder packed, e.g. rf4mp\test_host\Rune Factory 4 Special) and M_HOSTSTATE {in the world,
 * slot file (default 3), that file's stamp}. It answers M_SAVESREQ with the folder and the state again,
 * logs M_LOADED (the slot the guest loaded), the guest's player flags, a changed name, M_CHAT and
 * M_EMOTE, and never sends a snapshot
 * (the guest stays unsynced and puts its character in place 300 frames after arriving).
 * Commands (BOT_CMD, default bot_cmd.txt in the current folder; read, then deleted), one per line:
 *   state W S      send M_HOSTSTATE in_world W, slot file S (-1 = none)
 *   touch          set the slot file's last-write time to now and send the new state, as a host save
 *                  does (the guest's copy is then older; it asks for the folder again at its title)
 *   text T         send M_TEXT T
 *   chat T         send M_CHAT T from player 1 (the guest's chat log shows it; the guest is never synced
 *                  here, so its own lines do not come back: mp.c sends chat only when synced)
 *   emote N        send M_EMOTE icon N from player 1 (needs the host's puppet, so nothing shows here)
 *   quit
 *
 * Several guests (bots or games) may join at once; like mp.c's accept_guest it keeps each link's guest
 * id and drops an older link of the same player (also with every slot taken: net.c asks with peer -1),
 * and when a guest leaves it tells the others (M_PEERLEFT).
 *
 * BOT_SYNC=1 makes it a whole host for 3+ player tests with bot guests (tests/session_test.c): a fake
 * memory image with the real region catalogue (state_sync.c), a full snapshot for a guest that loaded the
 * host's slot file (M_TEXT "another save file" otherwise), region deltas every 100 ms (a guest's change
 * reaches the others through it), its own M_PLAYER every 50 ms (room 100, walking), its name "host"
 * every 5 s, and the relays of mp.c's handle_msg: M_PLAYER and M_COMPANIONS to the other synced guests
 * (unreliable), M_CHAT and M_EMOTE to the other synced guests, M_NAME and M_VITALS to the other
 * connected guests, each with the sender's player number put in. Its own gold (1000 at the start) is
 * logged when a delta changes it. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"
#include "proto.h"
#include "savepack.h"
#include "version.h"
#include "sharedfiles.h"
#include "chat.h"
#include "emotes.h"
#include "state_sync.h"
#include "state_regions.h"

static uint32_t s_stamp, s_size;
static char     s_folder[MAX_PATH];
static int      s_inWorld = 1, s_slot = 3;

/* the guests, as mp.c's Peer table */
typedef struct { int connected, synced, lastFlags; int16_t slot; uint64_t id; } BotPeer;
static BotPeer  s_p[MAX_PEERS];
static int      s_sync;                  /* BOT_SYNC: a whole host (snapshots, deltas, relays) */
static uint8_t *s_image, *s_scratch;
static int      s_wallet = -1;
#define SCRATCH_BYTES (1 << 20)

static void logf_(const char *fmt, ...)
{
    va_list ap;
    printf("[%6lu] ", (unsigned long)(GetTickCount() % 1000000));
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    putchar('\n');
    fflush(stdout);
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

static void bot_version_init(void)   /* the identity of build\rf4mpdriver.dll (the last build.bat run) */
{
    wchar_t dll[MAX_PATH], *slash;
    GetModuleFileNameW(NULL, dll, MAX_PATH - 20);
    dll[MAX_PATH - 21] = 0;
    if ((slash = wcsrchr(dll, L'\\'))) slash[1] = 0;
    wcscat(dll, L"rf4mpdriver.dll");
    version_init(NULL, dll);   /* the id comes from build\buildid.h; the DLL is hashed only without git */
}

static int accept_guest(int peer, const void *blob, int len, void *reply, int *replyLen)
{
    const JoinBlob *b = (const JoinBlob *)blob;
    JoinReply *r = (JoinReply *)reply;
    int mm;
    memset(r, 0, sizeof *r);
    r->proto = PROTO;
    *replyLen = sizeof *r;
    if (len < (int)sizeof *b || b->proto != PROTO) { strcpy(r->why, "different mod version"); return 0; }
    if (b->exeStamp != s_stamp || b->exeSize != s_size) { strcpy(r->why, "different game version"); return 0; }
    r->build = version_id(); memcpy(r->label, version_label(), sizeof r->label);
    if (!version_check(b->build, b->label, b->flags & JF_IGNORE_VERSION, r->why, sizeof r->why, &mm)) { logf_("refused: %s", r->why); return 0; }
    if (mm) logf_("guest %.24s: a different mod build, let through by an override", b->name);
    {   /* the same player again (its game restarted): the old link goes first (mp.c accept_guest) */
        static uint64_t linkId[MAX_PEERS];
        int j;
        for (j = 1; j < MAX_PEERS; j++)
            if (j != peer && linkId[j] == b->guestId && net_drop(j, NET_BYE_REPLACED))
                logf_("player %d connected again%s; the old link was dropped", j + 1, peer > 0 ? "" : " (session full)");
        if (peer > 0 && peer < MAX_PEERS) linkId[peer] = b->guestId;
    }
    if (peer <= 0 || peer >= MAX_PEERS) { strcpy(r->why, "the session is full"); return 0; }
    r->accepted = 1;
    r->you = (uint8_t)peer;
    return 1;
}

static void send_state(int peer)
{
    MsgHostState m;
    uint32_t size = 0;
    uint64_t mt = 0;
    memset(&m, 0, sizeof m);
    m.type = M_HOSTSTATE;
    m.in_world = (uint8_t)s_inWorld;
    m.slot_file = (int16_t)(s_inWorld ? s_slot : -1);
    m.bank = (uint8_t)(s_slot > 20);
    if (s_inWorld && s_slot > 0 && savepack_stamp(s_folder, s_slot, &size, &mt)) { m.file_size = size; m.file_mtime = mt; }
    net_send(peer, 1, &m, sizeof m);
    logf_("sent host state: in_world %d, slot file %d, %u bytes, stamp %016llX", m.in_world, m.slot_file, size, (unsigned long long)mt);
}

static void send_saves(int peer)
{
    int n = 0;
    uint8_t *pack = savepack_build(s_folder, M_SAVES, &n, logf_);
    if (!pack) { logf_("could not pack %s", s_folder); return; }
    net_send(peer, 1, pack, n);
    free(pack);
}

static void touch_slot(void)
{
    char path[MAX_PATH];
    HANDLE f;
    FILETIME ft;
    snprintf(path, sizeof path, "%s\\rf4_s%02d.sav", s_folder, s_slot);
    f = CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { logf_("touch: cannot open %s", path); return; }
    GetSystemTimeAsFileTime(&ft);
    SetFileTime(f, NULL, NULL, &ft);
    CloseHandle(f);
    logf_("touch: %s is newer now", path);
}

/* Returns 0 to quit. */
static int run_command(char *line, int peer)
{
    char cmd[16] = "";
    int a, b;
    if (sscanf(line, "%15s", cmd) != 1) return 1;
    if (!strcmp(cmd, "quit")) return 0;
    if (!strcmp(cmd, "state") && sscanf(line, "%*s %d %d", &a, &b) == 2) {
        s_inWorld = a != 0;
        if (b > 0) s_slot = b;
        if (peer > 0) send_state(peer);
    } else if (!strcmp(cmd, "touch")) {
        touch_slot();
        if (peer > 0) send_state(peer);
    } else if (!strcmp(cmd, "text")) {
        char msg[200];
        int n;
        const char *t = line + 4;
        while (*t == ' ') t++;
        msg[0] = M_TEXT;
        n = (int)strcspn(t, "\r\n");
        if (n > (int)sizeof msg - 2) n = (int)sizeof msg - 2;
        memcpy(msg + 1, t, n);
        msg[n + 1] = 0;
        if (peer > 0) net_send(peer, 1, msg, n + 2);
    } else if (!strcmp(cmd, "chat")) {
        uint8_t m[3 + CHAT_TEXT_BYTES];
        int n;
        const char *t = line + 4;
        while (*t == ' ') t++;
        n = (int)strcspn(t, "\r\n");
        if (n > CHAT_TEXT_BYTES - 1) n = CHAT_TEXT_BYTES - 1;
        m[0] = M_CHAT; m[1] = 0; m[2] = (uint8_t)n;
        memcpy(m + 3, t, n);
        if (peer > 0 && n > 0) { net_send(peer, 1, m, 3 + n); logf_("chat sent: %.*s", n, t); }
    } else if (!strcmp(cmd, "emote") && sscanf(line, "%*s %d", &a) == 1 && a > 0 && a < 256) {
        uint8_t m[3];
        m[0] = M_EMOTE; m[1] = 0; m[2] = (uint8_t)a;
        if (peer > 0) { net_send(peer, 1, m, sizeof m); logf_("emote %d sent", a); }
    } else logf_("unknown command: %s", line);
    return 1;
}

static int poll_commands(const char *path, int peer)
{
    static DWORD last;
    char line[256];
    FILE *f;
    int go = 1;
    if (GetTickCount() - last < 250) return 1;
    last = GetTickCount();
    if (!(f = fopen(path, "r"))) return 1;
    while (go && fgets(line, sizeof line, f)) go = run_command(line, peer);
    fclose(f);
    DeleteFileA(path);
    return go;
}

static int ready(void *ctx) { (void)ctx; return 1; }

static void sync_init(void)
{
    int i;
    s_image = (uint8_t *)VirtualAlloc(NULL, 16u << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    s_scratch = (uint8_t *)malloc(SCRATCH_BYTES);
    {   /* the crop tiles behind the map work pointer, as in bot_guest.c */
        uint8_t *work = (uint8_t *)calloc(1, 256);
        for (i = 0; i < 9; i++) *(uint8_t **)(work + 72 + 8 * i) = (uint8_t *)calloc(76, 64);
        *(uint8_t **)(s_image + 0xE95D50) = work;
    }
    ss_init(1, s_image, NULL, 0, ready, NULL);
    for (i = 0; i < STATE_REGION_COUNT; i++) if (!strcmp(g_state_regions[i].name, "gold")) s_wallet = i;
    if (s_wallet >= 0) *(uint32_t *)(s_image + g_state_regions[s_wallet].base_rva) = 1000;   /* the host's gold */
}

static uint32_t host_gold(void) { return s_wallet >= 0 ? *(uint32_t *)(s_image + g_state_regions[s_wallet].base_rva) : 0; }

static void send_full(int peer)
{
    MsgFull *m = (MsgFull *)s_scratch;
    int n;
    m->type = M_FULL; m->hasPayload = 0; m->night = 0;
    n = ss_full_snapshot_for_peer(peer - 1, s_scratch + sizeof *m, SCRATCH_BYTES - (int)sizeof *m);
    if (n < 0) { logf_("full snapshot needs %d bytes; not sent", -n); return; }
    net_send(peer, 1, s_scratch, (int)sizeof *m + n);
    s_p[peer].synced = 1;
    logf_("player %d synced: full snapshot %d bytes (host gold %u)", peer + 1, n, host_gold());
}

/* mp.c handle_msg's relay: the sender's number into byte 1, to the other guests that are synced
 * (synced = 1) or connected (synced = 0) */
static void relay(int from, int synced, int reliable, uint8_t *msg, int len)
{
    int i;
    msg[1] = (uint8_t)from;
    for (i = 1; i < MAX_PEERS; i++)
        if (i != from && s_p[i].connected && (!synced || s_p[i].synced)) net_send(i, reliable, msg, len);
}

static void sync_tick(void)
{
    static DWORD lastState, lastDelta, lastName;
    static uint16_t step;
    DWORD now = GetTickCount();
    int i;
    if (now - lastState >= 50) {   /* the host's own player, walking in room 100 */
        MsgPlayer m;
        lastState = now;
        memset(&m, 0, sizeof m);
        m.type = M_PLAYER; m.from = 0; m.flags = PF_IN_WORLD; m.slotFile = (int16_t)s_slot;
        m.st.map = 100; m.st.x = (1000 + (step++ % 200)) << 12; m.st.y = 800 << 12;
        for (i = 1; i < MAX_PEERS; i++) if (s_p[i].synced) net_send(i, 0, &m, sizeof m);
    }
    if (now - lastDelta >= 100) {
        lastDelta = now;
        for (i = 1; i < MAX_PEERS; i++) {
            int n;
            if (!s_p[i].synced) continue;
            s_scratch[0] = M_DELTA;
            n = ss_collect_for_peer(i - 1, s_scratch + 1, SCRATCH_BYTES - 1);
            if (n > 0) net_send(i, 1, s_scratch, n + 1);
        }
    }
    if (now - lastName >= 5000) {   /* the host's name (mp.c hud_frame); the guests' are relayed as they come */
        MsgName m;
        lastName = now;
        memset(&m, 0, sizeof m);
        m.type = M_NAME; m.from = 0; strcpy(m.name, "host");
        for (i = 1; i < MAX_PEERS; i++) if (s_p[i].connected) net_send(i, 1, &m, sizeof m);
    }
}

int main(int argc, char **argv)
{
    int port, secs, peer = -1;
    const char *cmdPath = getenv("BOT_CMD") ? getenv("BOT_CMD") : "bot_cmd.txt";
    uint32_t options = getenv("BOT_OPTIONS") ? (uint32_t)strtoul(getenv("BOT_OPTIONS"), NULL, 16) : 0xB0B;   /* options.c's session defaults */
    static char lastName[MAX_PEERS][24];
    DWORD start;
    if (argc < 3) { printf("usage: bot_host <RF4S.exe> <save folder> [slot file] [port] [seconds]\n"); return 2; }
    if (!exe_identity(argv[1], &s_stamp, &s_size)) { printf("cannot read %s\n", argv[1]); return 2; }
    strncpy(s_folder, argv[2], sizeof s_folder - 1);
    s_slot = argc > 3 ? atoi(argv[3]) : 3;
    port = argc > 4 ? atoi(argv[4]) : 47774;
    secs = argc > 5 ? atoi(argv[5]) : 300;
    DeleteFileA(cmdPath);
    s_sync = getenv("BOT_SYNC") && atoi(getenv("BOT_SYNC"));
    if (s_sync) sync_init();
    net_init(logf_);
    bot_version_init();
    logf_("mod build %s (id %016llX, %s)", version_label(), (unsigned long long)version_id(), version_source());
    if (!net_host((uint16_t)port, accept_guest)) { logf_("cannot open UDP %d", port); return 1; }
    logf_("bot host on UDP %d: folder %s, slot file %d", port, s_folder, s_slot);
    start = GetTickCount();
    for (;;) {
        NetEvent ev;
        if (GetTickCount() - start > (DWORD)secs * 1000) break;
        if (!net_poll(&ev)) {
            if (!poll_commands(cmdPath, peer)) break;
            if (s_sync) sync_tick();
            Sleep(2);
            continue;
        }
        if (ev.type == NET_EV_CONNECT) {
            MsgOptions mo;
            peer = ev.peer;
            memset(&s_p[peer], 0, sizeof s_p[peer]);
            s_p[peer].connected = 1; s_p[peer].slot = -1; s_p[peer].lastFlags = -1;
            if (ev.len >= (int)sizeof(JoinBlob)) s_p[peer].id = ((JoinBlob *)ev.data)->guestId;
            if (s_sync) ss_peer_join(peer - 1);
            logf_("player %d joined (id %016llX)", peer + 1, (unsigned long long)s_p[peer].id);
            mo.type = M_OPTIONS; mo.bits = options;
            net_send(peer, 1, &mo, sizeof mo);
            {   /* an empty shared-file list, as a host without shared folders sends */
                MsgShareList sl;
                sl.type = M_SHARELIST; sl.count = 0;
                net_send(peer, 1, &sl, sizeof sl);
            }
            send_saves(peer);
            send_state(peer);
        } else if (ev.type == NET_EV_DISCONNECT) {
            logf_("player %d left (reason %d)", ev.peer + 1, ev.code);
            if (ev.peer > 0 && ev.peer < MAX_PEERS) {   /* the others forget it too (mp.c pump_network) */
                MsgPeerLeft pl;
                int j;
                memset(&s_p[ev.peer], 0, sizeof s_p[ev.peer]);
                lastName[ev.peer][0] = 0;
                if (s_sync) ss_peer_leave(ev.peer - 1);
                pl.type = M_PEERLEFT; pl.player = (uint8_t)ev.peer; pl.reason = (uint8_t)ev.code;
                for (j = 1; j < MAX_PEERS; j++) if (s_p[j].connected) net_send(j, 1, &pl, sizeof pl);
            }
            if (ev.peer == peer) peer = -1;
        } else if (ev.type == NET_EV_MSG && ev.len >= 1) {
            switch (ev.data[0]) {
            case M_LOADED:
                if (ev.len >= (int)sizeof(MsgLoaded)) {
                    int16_t sl = ((MsgLoaded *)ev.data)->slotFile;
                    logf_("player %d M_LOADED: slot file %d%s", ev.peer + 1, sl, sl == s_slot ? " (the host's slot)" : "");
                    s_p[ev.peer].slot = sl;
                    if (!s_sync) break;
                    s_p[ev.peer].synced = 0;   /* as mp.c: a load re-joins the snapshot */
                    ss_peer_leave(ev.peer - 1);
                    ss_peer_join(ev.peer - 1);
                    if (sl == s_slot && s_inWorld) send_full(ev.peer);
                    else if (sl >= 0) {
                        static const char txt[] = "\x07" "The host is playing another save file.";
                        net_send(ev.peer, 1, txt, sizeof txt);
                        logf_("player %d loaded slot file %d, the host plays %d: not synced", ev.peer + 1, sl, s_slot);
                    }
                }
                break;
            case M_DELTA:
                if (s_sync && s_p[ev.peer].synced) {
                    uint32_t before = host_gold();
                    if (ss_apply_from_peer(ev.peer - 1, ev.data + 1, ev.len - 1) < 0) logf_("player %d sent a malformed delta", ev.peer + 1);
                    if (host_gold() != before) logf_("host gold %u -> %u (from player %d)", before, host_gold(), ev.peer + 1);
                }
                break;
            case M_COMPANIONS:
                if (s_sync && s_p[ev.peer].synced && ev.len >= 2) relay(ev.peer, 1, 0, ev.data, ev.len);
                break;
            case M_VITALS:
                if (s_sync && ev.len >= (int)sizeof(MsgVitals)) relay(ev.peer, 0, 0, ev.data, ev.len);
                break;
            case M_SAVESREQ:
                logf_("guest asked for the save folder again");
                send_saves(ev.peer);
                send_state(ev.peer);
                break;
            case M_PLAYER:
                if (ev.len >= (int)sizeof(MsgPlayer)) {
                    MsgPlayer *m = (MsgPlayer *)ev.data;
                    if (m->flags != s_p[ev.peer].lastFlags) {
                        s_p[ev.peer].lastFlags = m->flags;
                        logf_("player %d flags %02X, slot file %d, room %u", ev.peer + 1, m->flags, m->slotFile, m->st.map);
                    }
                    if (s_sync && s_p[ev.peer].synced) relay(ev.peer, 1, 0, ev.data, ev.len);   /* not an unsynced guest's (mp.c) */
                }
                break;
            case M_NAME:
                if (ev.len >= (int)sizeof(MsgName)) {
                    if (strncmp(lastName[ev.peer], ((MsgName *)ev.data)->name, sizeof lastName[0])) {
                        memcpy(lastName[ev.peer], ((MsgName *)ev.data)->name, sizeof lastName[0]);
                        lastName[ev.peer][sizeof lastName[0] - 1] = 0;
                        logf_("player %d name: %.24s", ev.peer + 1, lastName[ev.peer]);
                    }
                    if (s_sync) relay(ev.peer, 0, 1, ev.data, ev.len);
                }
                break;
            case M_CHAT:
                if (ev.len >= 3 && ev.len >= 3 + ev.data[2]) {
                    logf_("chat from player %d: %.*s", ev.peer + 1, ev.data[2], (const char *)ev.data + 3);
                    if (s_sync && s_p[ev.peer].synced) relay(ev.peer, 1, 1, ev.data, ev.len);
                }
                break;
            case M_EMOTE:
                if (ev.len >= 3) {
                    logf_("emote from player %d: icon %u", ev.peer + 1, ev.data[2]);
                    if (s_sync && s_p[ev.peer].synced) relay(ev.peer, 1, 1, ev.data, ev.len);
                }
                break;
            case M_PAYLOAD:
                logf_("guest character upload (%d B)", ev.len);
                break;
            }
        }
        net_free(ev.data);
    }
    logf_("done");
    net_shutdown();
    return 0;
}
