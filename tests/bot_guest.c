/* Headless test guest: joins a real host game without a second game instance (two RF4S instances
 * crash some VMs' graphics drivers).
 *
 *   bot_guest.exe <RF4S.exe path> <slot file> [host] [port] [seconds]
 *
 * It joins with RF4S.exe's identity, receives the save folder, reports the slot as loaded, applies the
 * host's full snapshot to a fake memory image, and then:
 *   - echoes the host's player state back as its own, 48 units to the left (the host sees a puppet);
 *   - after 15 s adds 500 G through a wallet delta (the host's gold must rise by 500);
 *   - after 25 s reports "in bed" (a host that is waiting in bed then sleeps);
 *   - logs every world delta it receives (region names and sizes). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"
#include "state_sync.h"
#include "state_regions.h"
#include "proto.h"

#define IMAGE_BYTES (16u << 20)

static void logf_(const char *fmt, ...)
{
    va_list ap;
    printf("[%6lu] ", (unsigned long)(GetTickCount() % 1000000));
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static int ready(void *ctx) { (void)ctx; return 1; }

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

int main(int argc, char **argv)
{
    JoinBlob b;
    JoinReply r;
    int rl = sizeof r, me, slot, port, secs, wallet = -1, i, sentGold = 0;
    const char *host;
    uint8_t *image, out[65536];
    DWORD start;
    MsgLoaded ml;
    if (argc < 3) { printf("usage: bot_guest <RF4S.exe> <slot file> [host] [port] [seconds]\n"); return 2; }
    slot = atoi(argv[2]);
    host = argc > 3 ? argv[3] : "127.0.0.1";
    port = argc > 4 ? atoi(argv[4]) : 47774;
    secs = argc > 5 ? atoi(argv[5]) : 60;
    b.proto = PROTO; b.guestId = 0xB07B07B07ull;
    if (!exe_identity(argv[1], &b.exeStamp, &b.exeSize)) { printf("cannot read %s\n", argv[1]); return 2; }
    image = (uint8_t *)VirtualAlloc(NULL, IMAGE_BYTES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    ss_init(0, image, NULL, 0, ready, NULL);
    for (i = 0; i < STATE_REGION_COUNT; i++) if (!strcmp(g_state_regions[i].name, "gold")) wallet = i;

    net_init(logf_);
    memset(&r, 0, sizeof r);
    i = net_connect(host, (uint16_t)port, &b, sizeof b, 20000, &r, &rl);
    if (i != NET_OK || !r.accepted) { logf_("join failed (%d): %.64s", i, r.why); return 1; }
    me = r.you;
    logf_("joined as player %d", me + 1);
    ml.type = M_LOADED; ml.slotFile = (int16_t)slot;
    start = GetTickCount();
    for (;;) {
        NetEvent ev;
        DWORD t = GetTickCount() - start;
        if (t > (DWORD)secs * 1000) break;
        if (!net_poll(&ev)) {
            if (!sentGold && t > 15000 && wallet >= 0) {
                *(uint32_t *)(image + g_state_regions[wallet].base_rva) += 500;
                sentGold = 1;
                out[0] = M_DELTA;
                i = ss_collect(out + 1, sizeof out - 1);
                logf_("sent +500 G (%d B delta); host gold should rise", i);
                if (i > 0) net_send(0, 1, out, i + 1);
            }
            Sleep(2);
            continue;
        }
        if (ev.type == NET_EV_DISCONNECT) { logf_("host left"); break; }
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
            break;
        case M_DELTA:
            describe_delta(ev.data + 1, ev.len - 1);
            ss_apply(ev.data + 1, ev.len - 1, 1);
            break;
        case M_PLAYER:
            if (ev.len >= (int)sizeof(MsgPlayer)) {
                MsgPlayer *m = (MsgPlayer *)ev.data;
                m->from = (uint8_t)me;
                m->st.x -= 48 << 12;
                m->flags = PF_IN_WORLD | (t > 25000 ? PF_IN_BED : 0);
                net_send(0, 0, m, sizeof *m);
            }
            break;
        case M_OPTIONS:
            logf_("host options: %08X", ev.len >= 5 ? *(uint32_t *)(ev.data + 1) : 0);
            break;
        case M_TEXT:
            logf_("host says: %.*s", ev.len - 1, (const char *)ev.data + 1);
            break;
        }
        net_free(ev.data);
    }
    logf_("done");
    net_shutdown();
    return 0;
}
