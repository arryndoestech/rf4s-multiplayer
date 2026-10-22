#define _CRT_SECURE_NO_WARNINGS
/* Standalone test of the shared-files exchange (build: tests\build_tests.bat). The host and the guest
 * run in one process against two folders under %TEMP%; mp_send is a loopback queue. The index hook
 * (game memory) is not exercised. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <windows.h>
#include "../src/sharedfiles.h"

uint8_t *g_base;
int hook_call(uint32_t siteRva, uint32_t expectedRva, void *dest) { (void)siteRva; (void)expectedRva; (void)dest; return 0; }
int patch_bytes(uint32_t rva, const uint8_t *expect, const uint8_t *with, int n, const char *what)
{ (void)rva; (void)expect; (void)with; (void)n; (void)what; return 0; }
void mp_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }

/* loopback: the last message each side sent */
static uint8_t *s_msg[64];
static int      s_len[64], s_to[64], s_n;
void mp_send(int peer, int reliable, const void *msg, int len)
{
    (void)reliable;
    if (s_n < 64) { s_msg[s_n] = (uint8_t *)malloc(len); memcpy(s_msg[s_n], msg, len); s_to[s_n] = peer; s_len[s_n++] = len; }
}
static void drain(void) { while (s_n) free(s_msg[--s_n]); }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static void put(const char *path, const uint8_t *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    fwrite(p, 1, n, f);
    fclose(f);
}

static int same(const char *path, const uint8_t *p, size_t n)
{
    static uint8_t buf[1 << 20];
    FILE *f = fopen(path, "rb");
    size_t got;
    if (!f) return 0;
    got = fread(buf, 1, sizeof buf, f);
    fclose(f);
    return got == n && !memcmp(buf, p, n);
}

static int exists(const char *path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }

static void mkdirs(const char *root, const char *const *sub)
{
    char p[MAX_PATH];
    CreateDirectoryA(root, NULL);
    for (; *sub; sub++) { snprintf(p, sizeof p, "%s\\%s", root, *sub); CreateDirectoryA(p, NULL); }
}

int main(void)
{
    static uint8_t a[200000], b[5000], c[300];
    static const char *const hostDirs[] = { "Bundle", "Bundle\\mods", "Bundle\\mods\\archipelago", "Bundle\\mods\\archipelago\\sub", NULL };
    static const char *const guestDirs[] = { "rf4mp", "rf4mp\\guest", "rf4mp\\guest\\shared", NULL };
    char tmp[MAX_PATH], host[MAX_PATH], guest[MAX_PATH], p[MAX_PATH], line[160];
    int i, k;
    GetTempPathA(sizeof tmp, tmp);
    snprintf(host, sizeof host, "%srf4mp_share_test_host", tmp);
    snprintf(guest, sizeof guest, "%srf4mp_share_test_guest", tmp);
    for (i = 0; i < (int)sizeof a; i++) a[i] = (uint8_t)(i % 7);           /* packs well */
    for (i = 0; i < (int)sizeof b; i++) b[i] = (uint8_t)(rand() & 0xFF);    /* does not */
    memset(c, 'c', sizeof c);
    mkdirs(host, hostDirs);
    mkdirs(guest, guestDirs);
    snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\rf3NpcParam.bin", host);    put(p, a, sizeof a);
    snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\MAP_FIELD_01.rf4m", host);  put(p, b, sizeof b);
    snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\sub\\cached.texture", host); put(p, c, sizeof c);
    snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\.hidden", host);          put(p, c, 3);
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\cached.texture", guest);        put(p, c, sizeof c);   /* already the host's */
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\MAP_FIELD_01.rf4m", guest);     put(p, c, 10);         /* an older copy */
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\stale.bin", guest);             put(p, c, 5);          /* no longer shared */

    /* host: the list */
    sharedfiles_init(host, "mods\\archipelago;missing_folder", 0);
    sharedfiles_host_list(1);
    CHECK(s_n == 1 && s_msg[0][0] == M_SHARELIST && ((MsgShareList *)s_msg[0])->count == 3);
    {   /* guest: compares with its cache, asks for what differs (the init is per process: re-init as the guest) */
        uint8_t *list = s_msg[0];
        int len = s_len[0];
        s_n = 0;
        sharedfiles_init(guest, "", 1);
        sharedfiles_guest_list(list, len);
        free(list);
    }
    CHECK(s_n == 1 && s_msg[0][0] == M_SHAREREQ && ((MsgShareReq *)s_msg[0])->count == 2);
    CHECK(sharedfiles_guest_pending() == 2);
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\stale.bin", guest);
    CHECK(!exists(p));
    CHECK(sharedfiles_status(line, sizeof line) && strstr(line, "0 of the host's 3"));

    /* host: answers (its list is the guest's now in this one-process test: rebuild it as the host) */
    {
        uint8_t *req = s_msg[0];
        int len = s_len[0];
        uint8_t *files[8];
        int lens[8], nf;
        s_n = 0;
        sharedfiles_init(host, "mods\\archipelago", 0);
        sharedfiles_host_list(1);
        drain();
        sharedfiles_host_request(1, req, len);
        free(req);
        CHECK(s_n == 0);                                   /* queued: one file per host frame */
        for (k = 0; k < 4; k++) sharedfiles_host_tick();
        nf = s_n;
        CHECK(nf == 2);
        for (k = 0; k < nf; k++) { files[k] = s_msg[k]; lens[k] = s_len[k]; CHECK(files[k][0] == M_SHAREFILE); }
        CHECK(nf == 2 && ((MsgShareFile *)files[0])->comp + ((MsgShareFile *)files[1])->comp == 1);   /* one packed, one raw */
        s_n = 0;
        /* guest again: it needs its list back; replay the list it got */
        sharedfiles_init(guest, "", 1);
        {
            uint8_t *list;
            int llen;
            sharedfiles_init(host, "mods\\archipelago", 0);
            sharedfiles_host_list(1);
            list = s_msg[0]; llen = s_len[0]; s_n = 0;
            sharedfiles_init(guest, "", 1);
            sharedfiles_guest_list(list, llen);
            free(list);
            drain();
        }
        for (k = 0; k < nf; k++) { sharedfiles_guest_file(files[k], lens[k]); free(files[k]); }
    }
    CHECK(sharedfiles_guest_pending() == 0);
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\rf3NpcParam.bin", guest);   CHECK(same(p, a, sizeof a));
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\MAP_FIELD_01.rf4m", guest); CHECK(same(p, b, sizeof b));
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\cached.texture", guest);    CHECK(same(p, c, sizeof c));
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\.hidden", guest);           CHECK(!exists(p));
    /* the index build (game memory) does not run here: none of them is in use yet */
    CHECK(sharedfiles_status(line, sizeof line) && strstr(line, "0 of the host's 3 shared files in use"));

    /* a damaged file is not used */
    {
        MsgShareFile bad;
        uint8_t *list;
        int llen;
        sharedfiles_init(host, "mods\\archipelago", 0);
        snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\rf3NpcParam.bin", guest); DeleteFileA(p);
        sharedfiles_host_list(1);
        list = s_msg[0]; llen = s_len[0]; s_n = 0;
        sharedfiles_init(guest, "", 1);
        sharedfiles_guest_list(list, llen);
        free(list);
        CHECK(s_n == 1 && ((MsgShareReq *)s_msg[0])->count == 1);
        CHECK(sharedfiles_guest_pending() == 1);
        memset(&bad, 0, sizeof bad);
        bad.type = M_SHAREFILE; bad.index = 0xFFFF;
        sharedfiles_guest_file((uint8_t *)&bad, sizeof bad);   /* out of range: ignored */
        CHECK(sharedfiles_guest_pending() == 1);
        {   /* the right index, wrong bytes: counted as arrived, not used */
            uint8_t msg[sizeof(MsgShareFile) + 4];
            MsgShareFile *m = (MsgShareFile *)msg;
            memset(msg, 'x', sizeof msg);
            m->type = M_SHAREFILE; m->index = ((uint16_t *)((MsgShareReq *)s_msg[0] + 1))[0];
            m->comp = 0; m->size = m->packed = 4; m->hash = 1;
            sharedfiles_guest_file(msg, sizeof msg);
        }
        drain();
        CHECK(sharedfiles_guest_pending() == 0);
        CHECK(!exists(p));
        CHECK(sharedfiles_status(line, sizeof line) && strstr(line, "of the host's 3"));
    }

    /* the host answers every request: a file it cannot send comes back as SHARE_GONE; a size larger
     * than the message is refused; either way the guest stops waiting */
    {
        uint8_t *list, *req;
        int llen, rlen;
        sharedfiles_init(host, "mods\\archipelago", 0);
        snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\rf3NpcParam.bin", guest); DeleteFileA(p);
        sharedfiles_host_list(1);
        list = s_msg[0]; llen = s_len[0]; s_n = 0;
        sharedfiles_init(guest, "", 1);
        sharedfiles_guest_list(list, llen);
        free(list);
        CHECK(s_n == 1 && sharedfiles_guest_pending() == 1);
        req = s_msg[0]; rlen = s_len[0]; s_n = 0;
        ((uint16_t *)((MsgShareReq *)req + 1))[0] = 999;  /* an index the host does not have */
        sharedfiles_init(host, "mods\\archipelago", 0);
        sharedfiles_host_list(1);
        drain();
        sharedfiles_host_request(1, req, rlen);
        sharedfiles_host_tick();
        CHECK(s_n == 1 && ((MsgShareFile *)s_msg[0])->comp == SHARE_GONE);
        drain();
        free(req);
        {   /* the guest: GONE for its real index */
            MsgShareFile g;
            sharedfiles_init(host, "mods\\archipelago", 0);
            sharedfiles_host_list(1);
            list = s_msg[0]; llen = s_len[0]; s_n = 0;
            sharedfiles_init(guest, "", 1);
            sharedfiles_guest_list(list, llen);
            free(list);
            memset(&g, 0, sizeof g);
            g.type = M_SHAREFILE; g.index = ((uint16_t *)((MsgShareReq *)s_msg[0] + 1))[0]; g.comp = SHARE_GONE;
            drain();
            sharedfiles_guest_file((uint8_t *)&g, sizeof g);
            CHECK(sharedfiles_guest_pending() == 0 && !exists(p));
        }
        {   /* packed size beyond the message */
            uint8_t msg[sizeof(MsgShareFile) + 4];
            MsgShareFile *m = (MsgShareFile *)msg;
            sharedfiles_init(host, "mods\\archipelago", 0);
            sharedfiles_host_list(1);
            list = s_msg[0]; llen = s_len[0]; s_n = 0;
            sharedfiles_init(guest, "", 1);
            sharedfiles_guest_list(list, llen);
            free(list);
            memset(msg, 0, sizeof msg);
            m->type = M_SHAREFILE; m->index = ((uint16_t *)((MsgShareReq *)s_msg[0] + 1))[0];
            m->comp = 0; m->size = m->packed = 0x7FFFFFF0u;
            drain();
            sharedfiles_guest_file(msg, sizeof msg);
            CHECK(sharedfiles_guest_pending() == 0 && !exists(p));
        }
    }

    /* a host with nothing to share: the guest's cache empties */
    sharedfiles_init(host, "nothing_here", 0);
    sharedfiles_host_list(1);
    {
        uint8_t *list = s_msg[0];
        int llen = s_len[0];
        s_n = 0;
        sharedfiles_init(guest, "", 1);
        sharedfiles_guest_list(list, llen);
        free(list);
    }
    CHECK(s_n == 0 && sharedfiles_guest_pending() == 0 && !sharedfiles_status(line, sizeof line));
    snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\cached.texture", guest); CHECK(!exists(p));

    /* two guests whose lists differ: a file appears in the host's folder between player 2's connect
     * and player 3's, so index 0 is b_one.bin for player 2 and a_new.bin for player 3. The host keeps
     * the list each guest was sent: both get the file their own index names, and player 2 leaving
     * does not touch player 3's list. */
    {
        static const char *const twoDirs[] = { "Bundle\\mods\\two", NULL };
        static uint8_t one[700], nw[900];
        char guestA[MAX_PATH], guestB[MAX_PATH];
        uint8_t *list1, *list2, req[sizeof(MsgShareReq) + 2];
        int l1, l2;
        ShareEntry *e1, *e2;
        for (i = 0; i < (int)sizeof one; i++) one[i] = (uint8_t)(i * 3);
        for (i = 0; i < (int)sizeof nw; i++) nw[i] = (uint8_t)(i * 5 + 1);
        snprintf(guestA, sizeof guestA, "%srf4mp_share_test_guestA", tmp);
        snprintf(guestB, sizeof guestB, "%srf4mp_share_test_guestB", tmp);
        mkdirs(host, twoDirs);
        mkdirs(guestA, guestDirs);
        mkdirs(guestB, guestDirs);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\two\\a_new.bin", host); DeleteFileA(p);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\two\\b_one.bin", host); put(p, one, sizeof one);
        drain();
        sharedfiles_init(host, "mods\\two", 0);
        sharedfiles_host_list(1);
        CHECK(s_n == 1 && s_to[0] == 1);
        list1 = s_msg[0]; l1 = s_len[0]; s_n = 0;
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\two\\a_new.bin", host); put(p, nw, sizeof nw);
        sharedfiles_host_list(2);
        CHECK(s_n == 1 && s_to[0] == 2);
        list2 = s_msg[0]; l2 = s_len[0]; s_n = 0;
        e1 = (ShareEntry *)((MsgShareList *)list1 + 1);
        e2 = (ShareEntry *)((MsgShareList *)list2 + 1);
        CHECK(((MsgShareList *)list1)->count == 1 && ((MsgShareList *)list2)->count == 2);
        CHECK(!strcmp(e1[0].name, "b_one.bin") && !strcmp(e2[0].name, "a_new.bin") && !strcmp(e2[1].name, "b_one.bin"));
        /* both ask for their index 0 */
        ((MsgShareReq *)req)->type = M_SHAREREQ; ((MsgShareReq *)req)->count = 1;
        ((uint16_t *)((MsgShareReq *)req + 1))[0] = 0;
        sharedfiles_host_request(1, req, sizeof req);
        sharedfiles_host_request(2, req, sizeof req);
        sharedfiles_host_tick(); sharedfiles_host_tick();
        CHECK(s_n == 2 && s_to[0] == 1 && s_to[1] == 2);
        if (s_n == 2) {
            MsgShareFile *f1 = (MsgShareFile *)s_msg[0], *f2 = (MsgShareFile *)s_msg[1];
            uint8_t *m1 = s_msg[0], *m2 = s_msg[1];
            int n1 = s_len[0], n2 = s_len[1];
            CHECK(f1->comp != SHARE_GONE && f1->size == sizeof one && f1->hash == e1[0].hash);
            CHECK(f2->comp != SHARE_GONE && f2->size == sizeof nw && f2->hash == e2[0].hash);
            s_n = 0;
            /* each guest takes the file its own list names */
            sharedfiles_init(guestA, "", 1);
            sharedfiles_guest_list(list1, l1);
            drain();
            sharedfiles_guest_file(m1, n1);
            CHECK(sharedfiles_guest_pending() == 0);
            snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\b_one.bin", guestA); CHECK(same(p, one, sizeof one));
            sharedfiles_init(guestB, "", 1);
            sharedfiles_guest_list(list2, l2);
            drain();
            sharedfiles_guest_file(m2, n2);
            CHECK(sharedfiles_guest_pending() == 1);           /* b_one.bin still to come */
            snprintf(p, sizeof p, "%s\\rf4mp\\guest\\shared\\a_new.bin", guestB); CHECK(same(p, nw, sizeof nw));
            free(m1); free(m2);
        }
        drain();
        /* player 2 leaves: its indexes mean nothing now, player 3's still do */
        sharedfiles_init(host, "mods\\two", 0);
        sharedfiles_peer_left(1);
        sharedfiles_host_request(1, req, sizeof req);
        ((uint16_t *)((MsgShareReq *)req + 1))[0] = 1;
        sharedfiles_host_request(2, req, sizeof req);
        sharedfiles_host_tick(); sharedfiles_host_tick();
        CHECK(s_n == 2 && ((MsgShareFile *)s_msg[0])->comp == SHARE_GONE);
        CHECK(s_n == 2 && s_to[1] == 2 && ((MsgShareFile *)s_msg[1])->comp != SHARE_GONE && ((MsgShareFile *)s_msg[1])->hash == e2[1].hash);
        drain();
        free(list1); free(list2);
        sharedfiles_peer_left(2);
    }

    {   /* joining from the title after a failed boot join (sharedfiles_guest_own_match): the index holds this
         * PC's own Bundle, so the host's list must be empty or each file this PC's own, same size and hash */
        static const uint8_t one[] = "own file one", two[] = "own file two", other[] = "another seed's file";
        static const char *const dirs[] = { "Bundle", "Bundle\\mods", "Bundle\\mods\\archipelago", NULL };
        char hostX[MAX_PATH], guestX[MAX_PATH];
        uint8_t *list = NULL, empty[sizeof(MsgShareList)];
        int llen = 0;
        snprintf(hostX, sizeof hostX, "%srf4mp_share_test_lhost", tmp);
        snprintf(guestX, sizeof guestX, "%srf4mp_share_test_lguest", tmp);
        mkdirs(hostX, dirs);
        mkdirs(guestX, dirs);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\one.bin", hostX);  put(p, one, sizeof one);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\two.rf4m", hostX); put(p, two, sizeof two);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\one.bin", guestX);  put(p, one, sizeof one);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\two.rf4m", guestX); put(p, two, sizeof two);
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\extra.bin", guestX); put(p, other, sizeof other);   /* not listed: allowed */
        drain();
        sharedfiles_init(hostX, "mods\\archipelago", 0);
        sharedfiles_host_list(1);
        CHECK(s_n == 1);
        if (s_n == 1) { llen = s_len[0]; list = (uint8_t *)malloc(llen); memcpy(list, s_msg[0], llen); }
        drain();
        memset(empty, 0, sizeof empty); empty[0] = M_SHARELIST;
        sharedfiles_init(guestX, "mods\\archipelago", 1);
        sharedfiles_guest_abort();
        CHECK(sharedfiles_guest_own_match(empty, sizeof empty) == 1);       /* the host shares nothing */
        CHECK(list && sharedfiles_guest_own_match(list, llen) == 1);         /* its files are this PC's own */
        CHECK(s_n == 0);                                                     /* nothing requested or written */
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\two.rf4m", guestX); put(p, other, sizeof other);
        CHECK(list && sharedfiles_guest_own_match(list, llen) == 0);         /* another file of that name */
        snprintf(p, sizeof p, "%s\\Bundle\\mods\\archipelago\\two.rf4m", guestX); DeleteFileA(p);
        CHECK(list && sharedfiles_guest_own_match(list, llen) == 0);         /* missing here */
        sharedfiles_init(guestX, "", 1);
        CHECK(list && sharedfiles_guest_own_match(list, llen) == 0);         /* no shared folders of its own */
        CHECK(sharedfiles_status(line, sizeof line) == 0);                  /* and nothing counts as in use */
        CHECK(list && sharedfiles_guest_own_match(list, 2) == 0);           /* short message */
        free(list);
    }

    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
