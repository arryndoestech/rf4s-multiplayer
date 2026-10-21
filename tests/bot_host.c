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
 *   quit */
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

static uint32_t s_stamp, s_size;
static char     s_folder[MAX_PATH];
static int      s_inWorld = 1, s_slot = 3;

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

int main(int argc, char **argv)
{
    int port, secs, peer = -1, lastFlags = -1;
    const char *cmdPath = getenv("BOT_CMD") ? getenv("BOT_CMD") : "bot_cmd.txt";
    uint32_t options = getenv("BOT_OPTIONS") ? (uint32_t)strtoul(getenv("BOT_OPTIONS"), NULL, 16) : 0xB0B;   /* options.c's session defaults */
    char lastName[24] = "";
    DWORD start;
    if (argc < 3) { printf("usage: bot_host <RF4S.exe> <save folder> [slot file] [port] [seconds]\n"); return 2; }
    if (!exe_identity(argv[1], &s_stamp, &s_size)) { printf("cannot read %s\n", argv[1]); return 2; }
    strncpy(s_folder, argv[2], sizeof s_folder - 1);
    s_slot = argc > 3 ? atoi(argv[3]) : 3;
    port = argc > 4 ? atoi(argv[4]) : 47774;
    secs = argc > 5 ? atoi(argv[5]) : 300;
    DeleteFileA(cmdPath);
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
            Sleep(2);
            continue;
        }
        if (ev.type == NET_EV_CONNECT) {
            MsgOptions mo;
            peer = ev.peer;
            logf_("player %d joined", peer + 1);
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
            if (ev.peer == peer) peer = -1;
        } else if (ev.type == NET_EV_MSG && ev.len >= 1) {
            switch (ev.data[0]) {
            case M_LOADED:
                if (ev.len >= (int)sizeof(MsgLoaded)) logf_("guest M_LOADED: slot file %d%s", ((MsgLoaded *)ev.data)->slotFile,
                                                           ((MsgLoaded *)ev.data)->slotFile == s_slot ? " (the host's slot)" : "");
                break;
            case M_SAVESREQ:
                logf_("guest asked for the save folder again");
                send_saves(ev.peer);
                send_state(ev.peer);
                break;
            case M_PLAYER:
                if (ev.len >= (int)sizeof(MsgPlayer) && ((MsgPlayer *)ev.data)->flags != lastFlags) {
                    lastFlags = ((MsgPlayer *)ev.data)->flags;
                    logf_("guest player flags %02X, slot file %d, room %u", lastFlags, ((MsgPlayer *)ev.data)->slotFile, ((MsgPlayer *)ev.data)->st.map);
                }
                break;
            case M_NAME:
                if (ev.len >= (int)sizeof(MsgName) && strncmp(lastName, ((MsgName *)ev.data)->name, sizeof lastName)) {
                    memcpy(lastName, ((MsgName *)ev.data)->name, sizeof lastName);
                    logf_("guest name: %.24s", lastName);
                }
                break;
            case M_CHAT:
                if (ev.len >= 3 && ev.len >= 3 + ev.data[2]) logf_("chat from player %d: %.*s", ev.peer + 1, ev.data[2], (const char *)ev.data + 3);
                break;
            case M_EMOTE:
                if (ev.len >= 3) logf_("emote from player %d: icon %u", ev.peer + 1, ev.data[2]);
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
