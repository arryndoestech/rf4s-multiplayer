/* fz_sharedfiles - sharedfiles.c's message handlers, against a scratch game folder (build\fuzz\work\
 * sharedfiles\game: Bundle\share holds two files, rf4mp\guest\shared is the guest's cache): the guest's
 * M_SHARELIST (sharedfiles_guest_list, _same_list, _own_match) and M_SHAREFILE (sharedfiles_guest_file,
 * XPRESS-packed or raw), and the host's M_SHAREREQ (sharedfiles_host_request + _host_tick: reads and
 * packs the listed files). The input is a sequence of [u8 op % 5][u16 len][len bytes]. The game's file
 * index hook is not run (game memory). Names that are DOS devices (CON, NUL, COM1, ...) are skipped
 * here so the fuzzer never opens a device; see the report about them. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fuzz.h"
#include "../../src/sharedfiles.h"
#include "../../src/xpress.h"

uint8_t *g_base;
int hook_call(uint32_t siteRva, uint32_t expectedRva, void *dest) { (void)siteRva; (void)expectedRva; (void)dest; return 0; }
int patch_bytes(uint32_t rva, const uint8_t *expect, const uint8_t *with, int n, const char *what)
{ (void)rva; (void)expect; (void)with; (void)n; (void)what; return 0; }
void mp_log(const char *fmt, ...) { (void)fmt; }
void mp_send(int peer, int reliable, const void *msg, int len)
{
    (void)reliable;
    if (peer < 0 || peer > 3 || len < 1 || !msg) fuzz_fail("mp_send(peer %d, len %d)", peer, len);
}

static char s_game[MAX_PATH];

static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    while (n--) { h ^= *p++; h *= 0x100000001B3ull; }
    return h;
}

static void put_file(const char *path, const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(p, 1, n, f); fclose(f); }
}

/* a DOS device name as a path's last part ("CON", "nul.txt", "COM1 ") */
static int is_device(const char *name)
{
    static const char *const dev[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "COM", "LPT" };
    char base[16];
    size_t i, k = 0;
    while (name[k] && name[k] != '.' && name[k] != ' ' && k < sizeof base - 1) { base[k] = name[k]; k++; }
    base[k] = 0;
    for (i = 0; i < sizeof dev / sizeof *dev; i++) {
        size_t l = strlen(dev[i]);
        if (_strnicmp(base, dev[i], l)) continue;
        if (i < 6 && !base[l]) return 1;
        if (i >= 6 && base[l] >= '0' && base[l] <= '9' && !base[l + 1]) return 1;
        if (i >= 6 && (uint8_t)base[l] >= 0xB9 && !base[l + 1]) return 1;   /* COM\xB9 etc. (superscripts) */
    }
    return 0;
}

static int list_has_device(const uint8_t *msg, int len)
{
    const MsgShareList *m = (const MsgShareList *)msg;
    const ShareEntry *e = (const ShareEntry *)(m + 1);
    int i;
    if (len < (int)sizeof *m) return 0;
    for (i = 0; i < m->count && (int)(sizeof *m + (i + 1) * sizeof *e) <= len; i++) {
        char nm[SHARE_NAME];
        memcpy(nm, e[i].name, SHARE_NAME);
        nm[SHARE_NAME - 1] = 0;
        if (is_device(nm)) return 1;
    }
    return 0;
}

const char *fuzz_name(void) { return "sharedfiles"; }

static uint8_t s_seedBuf[4096];
static size_t  s_seedN;
static void op(int code, const void *p, int n)
{
    s_seedBuf[s_seedN++] = (uint8_t)code;
    s_seedBuf[s_seedN++] = (uint8_t)n;
    s_seedBuf[s_seedN++] = (uint8_t)(n >> 8);
    memcpy(s_seedBuf + s_seedN, p, (size_t)n);
    s_seedN += (size_t)n;
}

void fuzz_init(void)
{
    char p[MAX_PATH];
    static uint8_t big[3000];
    uint8_t buf[1024];
    MsgShareList *l = (MsgShareList *)buf;
    ShareEntry *e = (ShareEntry *)(l + 1);
    MsgShareFile *f;
    MsgShareReq *q;
    uint32_t psize = 0;
    uint8_t *packed;
    int i;
    snprintf(s_game, sizeof s_game, "%s\\game", fuzz_workdir());
    CreateDirectoryA(s_game, NULL);
    snprintf(p, sizeof p, "%s\\Bundle", s_game); CreateDirectoryA(p, NULL);
    snprintf(p, sizeof p, "%s\\Bundle\\share", s_game); CreateDirectoryA(p, NULL);
    snprintf(p, sizeof p, "%s\\Bundle\\share\\hello.bin", s_game); put_file(p, "hello", 5);
    for (i = 0; i < (int)sizeof big; i++) big[i] = (uint8_t)(i % 7);
    snprintf(p, sizeof p, "%s\\Bundle\\share\\big.rf4m", s_game); put_file(p, big, sizeof big);
    sharedfiles_init(s_game, "share", 1);

    /* seed 1: a list of two, the raw file for entry 0, the packed one for entry 1 */
    memset(buf, 0, sizeof buf);
    l->type = M_SHARELIST; l->count = 2;
    strcpy(e[0].name, "hello.bin"); e[0].size = 5; e[0].hash = fnv64((const uint8_t *)"hello", 5);
    strcpy(e[1].name, "big.rf4m"); e[1].size = sizeof big; e[1].hash = fnv64(big, sizeof big);
    s_seedN = 0;
    op(0, buf, (int)(sizeof *l + 2 * sizeof *e));
    f = (MsgShareFile *)buf;
    memset(buf, 0, sizeof buf);
    f->type = M_SHAREFILE; f->index = 0; f->comp = 0; f->size = 5; f->packed = 5; f->hash = fnv64((const uint8_t *)"hello", 5);
    memcpy(f + 1, "hello", 5);
    op(1, buf, (int)sizeof *f + 5);
    packed = xpress_pack(big, sizeof big, &psize);
    if (packed && psize < sizeof buf - sizeof *f) {
        memset(buf, 0, sizeof buf);
        f->type = M_SHAREFILE; f->index = 1; f->comp = 1; f->size = sizeof big; f->packed = psize; f->hash = fnv64(big, sizeof big);
        memcpy(f + 1, packed, psize);
        op(1, buf, (int)(sizeof *f + psize));
    }
    free(packed);
    fuzz_seed(s_seedBuf, s_seedN);
    /* seed 2: a request for both and a bad index; the boot-join checks */
    s_seedN = 0;
    q = (MsgShareReq *)buf;
    q->type = M_SHAREREQ; q->count = 3;
    ((uint16_t *)(q + 1))[0] = 0; ((uint16_t *)(q + 1))[1] = 1; ((uint16_t *)(q + 1))[2] = 900;
    op(2, buf, (int)sizeof *q + 6);
    memset(buf, 0, sizeof buf);
    l->type = M_SHARELIST; l->count = 1;
    strcpy(e[0].name, "hello.bin"); e[0].size = 5; e[0].hash = fnv64((const uint8_t *)"hello", 5);
    op(3, buf, (int)(sizeof *l + sizeof *e));
    op(4, buf, (int)(sizeof *l + sizeof *e));
    fuzz_seed(s_seedBuf, s_seedN);
    fuzz_token("hello.bin", 9); fuzz_token("big.rf4m", 8); fuzz_token("..", 2); fuzz_token("\xFF", 1);
    fuzz_set_max(4096);
}

void fuzz_one(const uint8_t *data, size_t n)
{
    FuzzIn in = { data, n, 0 };
    int k;
    sharedfiles_guest_abort();
    sharedfiles_session_end();
    for (k = 0; k < 4; k++) sharedfiles_peer_left(k);
    while (fz_left(&in) >= 3) {
        int code = (int)(fz_u8(&in) % 5);
        size_t want = fz_u16(&in), got;
        const uint8_t *src = fz_take(&in, want, &got);
        uint8_t *m = (uint8_t *)malloc(got ? got : 1);   /* exactly the message: a read past it is caught */
        char line[200];
        if (!m) return;
        memcpy(m, src, got);
        switch (code) {
        case 0: if (!list_has_device(m, (int)got)) sharedfiles_guest_list(m, (int)got); break;
        case 1: sharedfiles_guest_file(m, (int)got); break;
        case 2:
            sharedfiles_host_list(1);
            sharedfiles_host_request(1, m, (int)got);
            for (k = 0; k < 64; k++) sharedfiles_host_tick();
            break;
        case 3: sharedfiles_guest_same_list(m, (int)got); break;
        case 4: sharedfiles_guest_own_match(m, (int)got); break;
        }
        if (sharedfiles_guest_pending() < 0) fuzz_fail("pending count below 0");
        sharedfiles_status(line, sizeof line);
        free(m);
    }
}
