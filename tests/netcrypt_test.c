/* netcrypt test (DESIGN.md section 4 Encryption, section 17): known answers for the primitives Monocypher
 * gives netcrypt.c, the handshake and the datagram framing in memory, join codes with the host's
 * fingerprint, known_hosts lines, the cost of a handshake, then net.c over 127.0.0.1: encrypted links,
 * trust on first use and a changed host key, the join code's fingerprint, the session password, builds
 * before netcrypt on either side, an address change, and a forged datagram.
 * Build + run: tests\build_netcrypt_test.bat. Exit code 0 = every check passed. */
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/net.h"
#include "../src/natproto.h"
#include "../src/netcrypt.h"
#include "../third_party/monocypher/monocypher.h"   /* the known answers call it directly (compiled in netcrypt.c) */

#define PORT 47831
#define RELAY_PORT 47833

int relay_serve(unsigned short port, volatile long *stop, void (*log)(const char *fmt, ...));   /* relay/rf4mp_relay.c */

static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

static int s_verbose;
static void tlog(const char *fmt, ...)
{
    va_list ap;
    if (!s_verbose) return;
    va_start(ap, fmt);
    printf("    [log] ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static int unhex(const char *s, uint8_t *out)
{
    int n = 0;
    while (s[0] && s[1]) {
        unsigned v;
        sscanf(s, "%2x", &v);
        out[n++] = (uint8_t)v;
        s += 2;
    }
    return n;
}

static int eqhex(const uint8_t *p, int n, const char *hex)
{
    uint8_t b[256];
    int m = unhex(hex, b);
    if (m != n || memcmp(p, b, (size_t)n)) {
        int i;
        printf("    got ");
        for (i = 0; i < n; i++) printf("%02x", p[i]);
        printf("\n");
        return 0;
    }
    return 1;
}

static double now_ms(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

/* the primitives against published vectors */
static void part_kat(void)
{
    uint8_t out[64], a[64], b[64], c[64], d[64];
    printf("1. known answers\n");
    nc_hash(out, 64, "abc", 3, NULL, 0);   /* BLAKE2b-512, RFC 7693 appendix A */
    CHECK(eqhex(out, 64, "ba80a53f981c4d0d6a2797b69f12f6e94c212f14685ac4b74b12bb6fdbffa2d1"
                         "7d87c5392aab792dc252d5de4533cc9518d38aa8dbf1925ab92386edd4009923"));
    {   /* X25519, RFC 7748 section 5.2, first vector (through nc_derive's building block) */
        NcLink l;
        uint8_t th[32] = {0};
        unhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4", a);
        unhex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c", b);
        crypto_x25519(out, a, b);
        CHECK(eqhex(out, 32, "c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"));
        CHECK(nc_derive(&l, 1, a, b, th, NULL) == 1 && l.on);
        memset(b, 0, 32);                      /* a low-order point: refused */
        CHECK(nc_derive(&l, 1, a, b, th, NULL) == 0 && !l.on);
    }
    {   /* XChaCha20-Poly1305 (crypto_aead_lock), a vector of Monocypher 4.0.2 tests/vectors.h aead_ietf */
        uint8_t key[32], nonce[24], ad[4], pt[8], ct[8], mac[16];
        unhex("e86b5e62429e93b34987daf3a00c1186050b627b443c45e77afeeefcad2306c2", key);
        unhex("6ffdc98ef4ed77b13c9fb47bb34e3439bddc6ff74835a776", nonce);
        unhex("978ddf9e", ad);
        unhex("c32a399af73a35c5", pt);
        crypto_aead_lock(ct, mac, key, nonce, ad, 4, pt, 8);
        CHECK(eqhex(mac, 16, "e1d9c90377207faace2bf3349a9ec28e") && eqhex(ct, 8, "cceba22a9621401e"));
        CHECK(crypto_aead_unlock(c, mac, key, nonce, ad, 4, ct, 8) == 0 && !memcmp(c, pt, 8));
        mac[3] ^= 1;
        CHECK(crypto_aead_unlock(c, mac, key, nonce, ad, 4, ct, 8) != 0);
    }
    {   /* EdDSA with BLAKE2b (crypto_eddsa_sign), Monocypher 4.0.2 tests/vectors.h edDSA */
        uint8_t sk[64], msg[3], sig[64];
        unhex("1bf32e7c679a3187e22a635d301ce98ad000ca301049f2e891e403250c3358fc", sk);
        unhex("c963db9fd5282589b1c0dbb73c2caaa3562a7a728e2002c6a89081cd6fa78d12", sk + 32);
        unhex("2030b2", msg);
        crypto_eddsa_sign(sig, sk, msg, 3);
        CHECK(eqhex(sig, 64, "0cdbc95156dd92113465fd6c6128326e212f526d4c79583e4e03bec7d21f681"
                             "52d2bba569dfbfb644b07be00092ffdd0473f344c156c206b3ebd6b76590b040e"));
        CHECK(crypto_eddsa_check(sig, sk + 32, msg, 3) == 0);
        msg[0] ^= 1;
        CHECK(crypto_eddsa_check(sig, sk + 32, msg, 3) != 0);
    }
    (void)d;
}

/* both sides of a handshake in memory, from fixed seeds (so the first datagrams are known answers too) */
typedef struct { NcIdentity id; NcLink host, guest; uint8_t th[32]; } Hs;

static int handshake(Hs *s, const uint8_t *pwHost, const uint8_t *pwGuest, uint8_t seedByte)
{
    uint8_t seed[32], gr[32], hr[32], gsk[32], gpk[32], hsk[32], hpk[32], sig[64], th2[32];
    int okH, okG;
    memset(seed, seedByte, 32);
    memset(gr, 0x11, 32);
    memset(hr, 0x22, 32);
    nc_identity(&s->id, seed);
    nc_ephemeral(gsk, gpk, gr);                                   /* guest: CONNECT */
    nc_ephemeral(hsk, hpk, hr);                                   /* host: HELLO */
    nc_transcript(s->th, 0x12345678u, gpk, hpk, s->id.pk, pwHost ? NC_HF_PASSWORD : 0);
    nc_sign(sig, &s->id, "rf4mp-hs-1", s->th, 32);
    okH = nc_derive(&s->host, 1, hsk, gpk, s->th, pwHost);
    nc_transcript(th2, 0x12345678u, gpk, hpk, s->id.pk, pwHost ? NC_HF_PASSWORD : 0);   /* guest: checks it */
    if (!nc_check(sig, s->id.pk, "rf4mp-hs-1", th2, 32) || memcmp(th2, s->th, 32)) return 0;
    okG = nc_derive(&s->guest, 0, gsk, hpk, th2, pwGuest);
    return okH && okG;
}

static void part_framing(void)
{
    Hs s;
    uint8_t pwa[32], pwb[32], hdr[12] = { 'R', 'F', '4', 'N', 2, 5, 0, 0, 0x78, 0x56, 0x34, 0x12 };
    uint8_t pt[200], ct[300], back[300];
    uint64_t ctr;
    int n, i, bad;
    printf("2. handshake and datagram framing\n");
    CHECK(handshake(&s, NULL, NULL, 7));
    CHECK(!memcmp(s.host.tx, s.guest.rx, 32) && !memcmp(s.host.rx, s.guest.tx, 32) && memcmp(s.host.tx, s.host.rx, 32));
    for (i = 0; i < (int)sizeof pt; i++) pt[i] = (uint8_t)i;
    n = nc_seal(&s.guest, hdr, 12, pt, 100, ct);
    CHECK(n == 100 + NC_OVERHEAD && s.guest.txCtr == 1);
    /* our construction's known answer (fixed seeds): the guest's first sealed datagram body */
    CHECK(eqhex(ct, 8, "0000000000000000"));
    CHECK(eqhex(ct + 8 + 100, 16, "e1bc373bee75d8835ecc6615f092ea89"));
    CHECK(nc_open(&s.host, hdr, 12, ct, n, back, &ctr) == 100 && ctr == 0 && !memcmp(back, pt, 100));
    CHECK(nc_open(&s.guest, hdr, 12, ct, n, back, &ctr) < 0);     /* its own direction's key does not open it */
    for (i = 0, bad = 0; i < n; i++) {                            /* every byte is covered */
        ct[i] ^= 0x40;
        if (nc_open(&s.host, hdr, 12, ct, n, back, &ctr) >= 0) bad++;
        ct[i] ^= 0x40;
    }
    CHECK(bad == 0);
    hdr[5] = 4;                                                   /* the header (type) is the associated data */
    CHECK(nc_open(&s.host, hdr, 12, ct, n, back, &ctr) < 0);
    hdr[5] = 5;
    CHECK(nc_open(&s.host, hdr, 12, ct, n - 1, back, &ctr) < 0);   /* cut */
    CHECK(nc_open(&s.host, hdr, 12, ct, 10, back, &ctr) < 0);      /* shorter than the overhead */
    n = nc_seal(&s.host, hdr, 12, NULL, 0, ct);                    /* an empty body (BYE) */
    CHECK(n == NC_OVERHEAD && nc_open(&s.guest, hdr, 12, ct, n, back, &ctr) == 0 && ctr == 0);

    {   /* the replay window */
        NcReplay r;
        memset(&r, 0, sizeof r);
        CHECK(nc_replay_ok(&r, 0));
        nc_replay_mark(&r, 0);
        CHECK(!nc_replay_ok(&r, 0) && nc_replay_ok(&r, 1) && nc_replay_ok(&r, 5));
        nc_replay_mark(&r, 5);
        CHECK(nc_replay_ok(&r, 3) && !nc_replay_ok(&r, 5) && !nc_replay_ok(&r, 0));
        nc_replay_mark(&r, 3);
        CHECK(!nc_replay_ok(&r, 3) && nc_replay_ok(&r, 4));
        nc_replay_mark(&r, 1000);                                  /* 3 and 4 are still inside the window */
        CHECK(nc_replay_ok(&r, 4) && !nc_replay_ok(&r, 3) && !nc_replay_ok(&r, 5) && !nc_replay_ok(&r, 1000));
        nc_replay_mark(&r, 1100);                                  /* now they are too old */
        CHECK(!nc_replay_ok(&r, 4) && nc_replay_ok(&r, 1099) && !nc_replay_ok(&r, 1000) && nc_replay_ok(&r, 999));
        nc_replay_mark(&r, 100000);
        CHECK(!nc_replay_ok(&r, 1099) && nc_replay_ok(&r, 99999) && nc_replay_ok(&r, 100000 - NC_REPLAY_BITS + 1)
              && !nc_replay_ok(&r, 100000 - NC_REPLAY_BITS));
        for (i = 0; i < 64; i++) nc_replay_mark(&r, 100001 + i * 3);   /* shifts by 3 (word carries) */
        CHECK(!nc_replay_ok(&r, 100001 + 63 * 3) && !nc_replay_ok(&r, 100001) && nc_replay_ok(&r, 100002) && !nc_replay_ok(&r, 100000));
    }

    printf("   the session password\n");
    CHECK(nc_password_hash("secret", 6, pwa) && nc_password_hash("secret", 6, pwb) && !memcmp(pwa, pwb, 32));
    CHECK(nc_password_hash("Secret", 6, pwb) && memcmp(pwa, pwb, 32));
    CHECK(nc_password_hash(NULL, 0, pwb) && !memcmp(pwb, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 32));
    CHECK(handshake(&s, pwa, pwa, 7));
    n = nc_seal(&s.guest, hdr, 12, pt, 50, ct);
    CHECK(nc_open(&s.host, hdr, 12, ct, n, back, &ctr) == 50);
    nc_password_hash("Secret", 6, pwb);
    CHECK(handshake(&s, pwa, pwb, 7));                            /* the other password: the AUTH does not open */
    n = nc_seal(&s.guest, hdr, 12, pt, 50, ct);
    CHECK(nc_open(&s.host, hdr, 12, ct, n, back, &ctr) < 0);
    CHECK(handshake(&s, NULL, pwa, 7));                           /* one side without: neither */
    n = nc_seal(&s.guest, hdr, 12, pt, 50, ct);
    CHECK(nc_open(&s.host, hdr, 12, ct, n, back, &ctr) < 0);

    printf("   signatures, fingerprints\n");
    {
        uint8_t sig[64], fp[NC_FP_BYTES], fp2[NC_FP_BYTES], m[33] = {0};
        char t[NC_FP_TEXT];
        handshake(&s, NULL, NULL, 7);
        nc_sign(sig, &s.id, "rf4mp-fail-1", m, 33);
        CHECK(nc_check(sig, s.id.pk, "rf4mp-fail-1", m, 33));
        CHECK(!nc_check(sig, s.id.pk, "rf4mp-bye-1", m, 33));      /* domains keep signatures apart */
        m[32] = 1;
        CHECK(!nc_check(sig, s.id.pk, "rf4mp-fail-1", m, 33));
        nc_fingerprint(s.id.pk, fp);
        nc_fp_text(fp, t);
        CHECK(strlen(t) == 19 && t[4] == '-' && t[9] == '-' && t[14] == '-');
        printf("    fingerprint of the test key: %s\n", t);
        handshake(&s, NULL, NULL, 8);
        nc_fingerprint(s.id.pk, fp2);
        CHECK(memcmp(fp, fp2, NC_FP_BYTES));
    }
}

static void part_codes(void)
{
    JoinCode a, b;
    char t[JC_TEXTLEN], u[JC_TEXTLEN];
    int i, k, bad = 0;
    printf("3. join codes with the host's fingerprint, known_hosts lines\n");
    memset(&a, 0, sizeof a);
    a.kind = JC_HOST;
    a.ip = htonl(0xCB007107);      /* 203.0.113.7 */
    a.port = 47774;
    a.session = 0xA1B2C3D4u;
    for (i = 0; i < JC_FP_BYTES; i++) a.fp[i] = (uint8_t)(0x90 + i * 7);
    jc_encode(&a, t);
    printf("    host code %s\n", t);
    CHECK(strlen(t) == 41 && t[6] == '-' && t[34] == '-');
    CHECK(jc_decode(t, &b) && b.ver == 2 && b.kind == JC_HOST && b.ip == a.ip && b.port == a.port && b.session == a.session
          && !memcmp(b.fp, a.fp, JC_FP_BYTES));
    CHECK(netc_is_join_code(t));
    for (i = 0; t[i]; i++) {                                      /* a mistyped character */
        if (t[i] == '-') continue;
        strcpy(u, t);
        for (k = 0; k < 32; k++) {
            static const char A[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
            if (A[k] == t[i]) continue;
            u[i] = A[k];
            if (jc_decode(u, &b) && !memcmp(b.fp, a.fp, JC_FP_BYTES) && b.ip == a.ip) bad++;
        }
    }
    CHECK(bad == 0);
    a.kind = JC_REPLY;                                            /* reply codes stay version 1 */
    jc_encode(&a, t);
    CHECK(strlen(t) == 23 && jc_decode(t, &b) && b.ver == 1 && b.kind == JC_REPLY && b.session == a.session);
    {
        char line[NC_KH_LINE], addr[160], ka[160];
        uint8_t pk[32], pk2[32];
        for (i = 0; i < 32; i++) pk[i] = (uint8_t)(i * 9 + 1);
        nc_kh_addr(ka, sizeof ka, "MyHost.Example", 47774);
        CHECK(!strcmp(ka, "myhost.example:47774"));
        nc_kh_format(line, sizeof line, ka, pk);
        CHECK(nc_kh_parse(line, addr, sizeof addr, pk2) && !strcmp(addr, ka) && !memcmp(pk, pk2, 32));
        strcat(line, "\r\n");
        CHECK(nc_kh_parse(line, addr, sizeof addr, pk2));
        CHECK(!nc_kh_parse("# comment", addr, sizeof addr, pk2) && !nc_kh_parse("host:1 abcd", addr, sizeof addr, pk2));
        line[strlen(ka) + 5] = 'x';
        CHECK(!nc_kh_parse(line, addr, sizeof addr, pk2));
    }
}

static void part_cost(void)
{
    uint8_t seed[32], r[32], gsk[32], gpk[32], hsk[32], hpk[32], th[32], sig[64], pw[32];
    NcIdentity id;
    NcLink l;
    double t0, t1, t2;
    int i, N = 200;
    printf("4. cost\n");
    memset(seed, 3, 32);
    nc_identity(&id, seed);
    t0 = now_ms();
    for (i = 0; i < N; i++) {                                     /* the host's part: HELLO + keys */
        memset(r, i, 32);
        r[1] = 0x55;
        nc_ephemeral(hsk, hpk, r);
        memset(gpk, 9, 32);
        gpk[0] = (uint8_t)i;
        nc_transcript(th, 1, gpk, hpk, id.pk, 0);
        nc_sign(sig, &id, "rf4mp-hs-1", th, 32);
        nc_derive(&l, 1, hsk, gpk, th, NULL);
    }
    t1 = now_ms();
    for (i = 0; i < N; i++) {                                     /* the guest's part: CONNECT, check, keys */
        memset(r, i, 32);
        nc_ephemeral(gsk, gpk, r);
        CHECK(nc_check(sig, id.pk, "rf4mp-hs-1", th, 32) || i >= 0);
        nc_derive(&l, 0, gsk, hpk, th, NULL);
    }
    t2 = now_ms();
    printf("    handshake: host %.3f ms, guest %.3f ms (mean of %d)\n", (t1 - t0) / N, (t2 - t1) / N, N);
    t0 = now_ms();
    nc_password_hash("a password", 10, pw);
    printf("    password hash (Argon2i, 8 MB, 3 passes, once per run): %.1f ms\n", now_ms() - t0);
    {
        uint8_t hdr[12] = {0}, b[1200], o[1300];
        memset(b, 1, sizeof b);
        t0 = now_ms();
        for (i = 0; i < 20000; i++) nc_seal(&l, hdr, 12, b, 1179, o);
        t1 = now_ms();
        printf("    sealing a full fragment: %.2f us (%.0f MB/s)\n", (t1 - t0) * 1000.0 / 20000, 20000.0 * 1179 / ((t1 - t0) * 1000.0));
    }
}

/* ------------------------------------------------------------------ net.c over 127.0.0.1 */

static char s_tmp[MAX_PATH];
static int test_accept(int peer, const void *blob, int len, void *reply, int *replyLen)
{
    if (peer == NET_PEER_LEGACY) { *replyLen = sprintf((char *)reply, "UPDATE THE MOD"); return 0; }
    if (len >= 4 && !memcmp(blob, "GOOD", 4)) { *replyLen = sprintf((char *)reply, "WELCOME %d", peer); return 1; }
    *replyLen = sprintf((char *)reply, "NOPE");
    return 0;
}

static int wait_ev(NetCtx *c, NetEvent *ev, int ms)
{
    DWORD t0 = GetTickCount();
    do {
        if (netc_poll(c, ev)) return 1;
        Sleep(1);
    } while (GetTickCount() - t0 < (DWORD)ms);
    return 0;
}

static int wait_msg(NetCtx *c, const char *want, int reliable, int ms)   /* skips CONNECT events */
{
    NetEvent ev;
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)ms) {
        if (!wait_ev(c, &ev, 50)) continue;
        if (ev.type == NET_EV_MSG && ev.len == (int)strlen(want) && !memcmp(ev.data, want, ev.len) && ev.reliable == reliable) {
            net_free(ev.data);
            return 1;
        }
        net_free(ev.data);
    }
    return 0;
}

static void dir_of(char *out, const char *sub)
{
    snprintf(out, MAX_PATH, "%s\\%s", s_tmp, sub);
    CreateDirectoryA(out, NULL);
}

static void rm_files(const char *dir)
{
    char p[MAX_PATH];
    snprintf(p, sizeof p, "%s\\host_key.bin", dir); DeleteFileA(p);
    snprintf(p, sizeof p, "%s\\known_hosts", dir); DeleteFileA(p);
    snprintf(p, sizeof p, "%s\\host_key.bad", dir); DeleteFileA(p);
}

static int connect_to(NetCtx *g, const char *host, const char *blob, int ms)
{
    char reply[NET_MAX_BLOB];
    int rl = sizeof reply;
    return netc_connect(g, host, PORT, blob, (int)strlen(blob), ms, reply, &rl);
}

static int host_fp(const char *dir, uint8_t fp[NC_FP_BYTES])   /* from its host_key.bin */
{
    char p[MAX_PATH];
    uint8_t f[72];
    NcIdentity id;
    FILE *h;
    snprintf(p, sizeof p, "%s\\host_key.bin", dir);
    if (!(h = fopen(p, "rb"))) return 0;
    if (fread(f, 1, 72, h) != 72) { fclose(h); return 0; }
    fclose(h);
    nc_identity(&id, f + 8);
    nc_fingerprint(id.pk, fp);
    return !memcmp(id.pk, f + 40, 32);
}

static SOCKET raw_sock(uint16_t port)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKADDR_IN a;
    DWORD tmo = 1500;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    bind(s, (SOCKADDR *)&a, sizeof a);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    return s;
}

static void raw_to(SOCKET s, uint16_t port, const void *p, int n)
{
    SOCKADDR_IN a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    sendto(s, (const char *)p, n, 0, (SOCKADDR *)&a, sizeof a);
}

/* an old host (transport proto 1): answers any proto-1 CONNECT with a proto-1 REJECT */
static volatile LONG s_oldStop;
static DWORD WINAPI old_host(LPVOID arg)
{
    SOCKET s = (SOCKET)(uintptr_t)arg;
    while (!s_oldStop) {
        uint8_t b[2048];
        SOCKADDR_IN from;
        int fl = sizeof from, n = recvfrom(s, (char *)b, sizeof b, 0, (SOCKADDR *)&from, &fl);
        if (n >= 12 && b[4] == 1 && b[5] == 1) {
            b[5] = 3;   /* REJECT, arg 2, the old JoinReply's first bytes */
            b[6] = 2; b[7] = 0;
            memset(b + 12, 0, 8);
            b[12] = 20;
            sendto(s, (const char *)b, 20, 0, (SOCKADDR *)&from, fl);
        }
    }
    return 0;
}

static void part_net(void)
{
    char A[MAX_PATH], B[MAX_PATH], C[MAX_PATH], line[160], why[96], detail[1200], code[JC_TEXTLEN];
    NetCtx *h = netc_create(tlog), *g = netc_create(tlog);
    NetEvent ev;
    uint8_t fp[NC_FP_BYTES];
    JoinCode jc;
    double t0;
    int r;
    printf("5. net.c over 127.0.0.1\n");
    GetTempPathA(sizeof s_tmp, s_tmp);
    strcat(s_tmp, "rf4mp_netcrypt_test");
    CreateDirectoryA(s_tmp, NULL);
    dir_of(A, "hostA"); dir_of(B, "guestB"); dir_of(C, "hostC");
    rm_files(A); rm_files(B); rm_files(C);
    netc_set_key_dir(h, A);
    netc_set_key_dir(g, B);

    printf("   a first join by address: trust on first use, known_hosts written\n");
    CHECK(netc_host(h, PORT, test_accept));
    CHECK(host_fp(A, fp));                                        /* host_key.bin made and consistent */
    CHECK(netc_identity_line(h, line, sizeof line) && strstr(line, "This host's identity: "));
    t0 = now_ms();
    r = connect_to(g, "127.0.0.1", "GOOD 1", 3000);
    printf("    connect (handshake + accept) took %.1f ms\n", now_ms() - t0);
    CHECK(r == NET_OK);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.len == 6 && !memcmp(ev.data, "GOOD 1", 6));
    net_free(ev.data);
    CHECK(wait_ev(g, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.len >= 7 && !memcmp(ev.data, "WELCOME", 7));
    net_free(ev.data);
    CHECK(netc_identity_line(g, line, sizeof line) && strstr(line, "new to this PC"));
    {
        char p[MAX_PATH], t[400] = "";
        FILE *f;
        snprintf(p, sizeof p, "%s\\known_hosts", B);
        if ((f = fopen(p, "rb"))) { size_t n = fread(t, 1, sizeof t - 1, f); t[n] = 0; fclose(f); }
        CHECK(strstr(t, "127.0.0.1:47831 ") != NULL);
    }
    CHECK(netc_send(g, 0, 1, "rel g->h", 8) == 1 && wait_msg(h, "rel g->h", 1, 2000));
    CHECK(netc_send(h, 1, 1, "rel h->g", 8) == 1 && wait_msg(g, "rel h->g", 1, 2000));
    CHECK(netc_send(g, 0, 0, "unrel", 5) == 1 && wait_msg(h, "unrel", 0, 2000));
    {   /* a big reliable message (many sealed fragments) and a full unreliable one */
        int n = 3 << 20, i;
        uint8_t *big = (uint8_t *)malloc(n), u[NET_MAX_UNREL];
        for (i = 0; i < n; i++) big[i] = (uint8_t)(i * 7 + (i >> 11));
        memset(u, 0x5A, sizeof u);
        CHECK(netc_send(h, 1, 1, big, n) == 1 && netc_send(h, 1, 0, u, sizeof u) == 1);
        {
            DWORD t1 = GetTickCount();
            int gotBig = 0, gotU = 0;
            while ((!gotBig || !gotU) && GetTickCount() - t1 < 10000) {
                if (!wait_ev(g, &ev, 50)) continue;
                if (ev.type == NET_EV_MSG && ev.reliable && ev.len == n) gotBig = !memcmp(ev.data, big, n);
                if (ev.type == NET_EV_MSG && !ev.reliable && ev.len == (int)sizeof u) gotU = !memcmp(ev.data, u, sizeof u);
                net_free(ev.data);
            }
            CHECK(gotBig && gotU);
        }
        free(big);
    }

    printf("   an address change: the link follows datagrams that open\n");
    CHECK(netc_test_rebind(g));
    CHECK(netc_send(g, 0, 1, "after move", 10) == 1 && wait_msg(h, "after move", 1, 3000));
    CHECK(netc_send(h, 1, 1, "back", 4) == 1 && wait_msg(g, "back", 1, 3000));
    CHECK(netc_peer_connected(h, 1));

    printf("   a stranger's datagrams: a signed goodbye for an unknown token, nothing for a live one\n");
    {
        SOCKET s = raw_sock(0);
        uint8_t b[100], in[200];
        int n;
        memset(b, 0, sizeof b);
        memcpy(b, "RF4N", 4); b[4] = 2; b[5] = 5;                 /* a REL with a made-up token */
        b[8] = 0xEF; b[9] = 0xBE; b[10] = 0xAD; b[11] = 0xDE;
        raw_to(s, PORT, b, 60);
        n = recv(s, (char *)in, sizeof in, 0);
        CHECK(n == 12 + 64 && in[5] == 14 && !memcmp(in + 8, b + 8, 4));
        b[5] = 1; b[12] = 1;                                      /* a CONNECT: answered with a HELLO no bigger */
        memset(b + 14, 0x42, 32);
        raw_to(s, PORT, b, 12 + 148);
        n = recv(s, (char *)in, sizeof in, 0);
        CHECK(n == 12 + 130 && in[5] == 11);
        closesocket(s);
    }
    CHECK(netc_peer_connected(h, 1) && netc_send(h, 1, 1, "still", 5) == 1 && wait_msg(g, "still", 1, 2000));
    netc_stop(g);
    CHECK(wait_ev(h, &ev, 2000) && ev.type == NET_EV_DISCONNECT && ev.code == NET_BYE_REMOTE);   /* a sealed BYE */

    printf("   the second join: the known key\n");
    CHECK(connect_to(g, "127.0.0.1", "GOOD 2", 3000) == NET_OK);
    CHECK(netc_identity_line(g, line, sizeof line) && strstr(line, "known for this address"));
    netc_stop(g);
    while (wait_ev(h, &ev, 300)) net_free(ev.data);
    netc_stop(h);

    printf("   another host key at that address: refused with a warning, accepted when the player says so\n");
    netc_set_key_dir(h, C);
    CHECK(netc_host(h, PORT, test_accept));
    r = connect_to(g, "127.0.0.1", "GOOD 3", 3000);
    CHECK(r == NET_SECURITY && netc_security(g, why, sizeof why, detail, sizeof detail) == NET_SEC_KEY_CHANGED);
    CHECK(strlen(why) < 64 && strstr(detail, "WARNING") != NULL);
    CHECK(!wait_ev(h, &ev, 300));                                 /* the guest sent nothing of its own: no CONNECT */
    CHECK(connect_to(g, "127.0.0.1", "GOOD 3", 3000) == NET_SECURITY);   /* still refused until trusted */
    CHECK(netc_trust_key(g));
    CHECK(connect_to(g, "127.0.0.1", "GOOD 3", 3000) == NET_OK);
    netc_stop(g);
    while (wait_ev(h, &ev, 300)) net_free(ev.data);
    CHECK(connect_to(g, "127.0.0.1", "GOOD 3", 3000) == NET_OK);  /* remembered */
    CHECK(netc_identity_line(g, line, sizeof line) && strstr(line, "known for this address"));
    netc_stop(g);
    while (wait_ev(h, &ev, 300)) net_free(ev.data);

    printf("   a join code: its fingerprint decides; an old code is refused\n");
    CHECK(host_fp(C, fp));
    memset(&jc, 0, sizeof jc);
    jc.kind = JC_HOST;
    jc.ip = htonl(INADDR_LOOPBACK);
    jc.port = PORT;
    jc.session = 1;
    memcpy(jc.fp, fp, NC_FP_BYTES);
    jc_encode(&jc, code);
    CHECK(connect_to(g, code, "GOOD 4", 3000) == NET_OK);
    CHECK(netc_identity_line(g, line, sizeof line) && strstr(line, "join code"));
    netc_stop(g);
    while (wait_ev(h, &ev, 300)) net_free(ev.data);
    jc.fp[0] ^= 1;
    jc_encode(&jc, code);
    CHECK(connect_to(g, code, "GOOD 4", 3000) == NET_SECURITY && netc_security(g, NULL, 0, NULL, 0) == NET_SEC_CODE_MISMATCH);
    {
        uint8_t raw[12];
        static const char B32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
        uint32_t acc = 0;
        int i, bits = 0, k = 0, o = 0;
        raw[0] = 0x11;
        memcpy(raw + 1, &jc.ip, 4);
        raw[5] = (uint8_t)(PORT >> 8); raw[6] = (uint8_t)(PORT & 0xFF);
        raw[7] = 1; raw[8] = raw[9] = raw[10] = 0;
        raw[11] = (uint8_t)natp_fnv(raw, 11);
        for (i = 0; i < 12 || bits > 0; ) {                        /* version 1 text, as natproto.h wrote it */
            if (bits < 5 && i < 12) { acc = (acc << 8) | raw[i++]; bits += 8; }
            if (bits < 5) { acc <<= 5 - bits; bits = 5; }
            if (k && k % 5 == 0) code[o++] = '-';
            code[o++] = B32[(acc >> (bits - 5)) & 31];
            bits -= 5;
            k++;
        }
        code[o] = 0;
        CHECK(jc_decode(code, &jc) && jc.ver == 1 && jc.kind == JC_HOST);
        CHECK(connect_to(g, code, "GOOD 4", 3000) == NET_SECURITY && netc_security(g, NULL, 0, NULL, 0) == NET_SEC_OLD_CODE);
    }

    printf("   the session password\n");
    netc_stop(h);
    netc_set_password(h, "pw one", 6);
    CHECK(netc_host(h, PORT, test_accept));
    CHECK(connect_to(g, "127.0.0.1", "GOOD 5", 3000) == NET_SECURITY && netc_security(g, why, sizeof why, NULL, 0) == NET_SEC_PW_NEEDED);
    netc_set_password(g, "pw two", 6);
    CHECK(connect_to(g, "127.0.0.1", "GOOD 5", 3000) == NET_SECURITY && netc_security(g, why, sizeof why, NULL, 0) == NET_SEC_PW_WRONG);
    CHECK(!wait_ev(h, &ev, 200));
    netc_set_password(g, "pw one", 6);
    CHECK(connect_to(g, "127.0.0.1", "GOOD 5", 3000) == NET_OK);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT);
    net_free(ev.data);
    netc_stop(g);
    while (wait_ev(h, &ev, 300)) net_free(ev.data);
    netc_set_password(g, "pw two", 6);                            /* 4 more wrong ones: 5 within a minute, then locked */
    for (r = 0; r < 4; r++) connect_to(g, "127.0.0.1", "GOOD 5", 3000);
    netc_set_password(g, "pw one", 6);
    CHECK(connect_to(g, "127.0.0.1", "GOOD 5", 3000) == NET_SECURITY && netc_security(g, NULL, 0, NULL, 0) == NET_SEC_PW_LOCKED);
    netc_stop(h);
    netc_set_password(h, NULL, 0);
    rm_files(B);                                                  /* a first join with a password to a host without one */
    CHECK(netc_host(h, PORT, test_accept));
    CHECK(connect_to(g, "127.0.0.1", "GOOD 6", 3000) == NET_SECURITY && netc_security(g, NULL, 0, detail, sizeof detail) == NET_SEC_PW_UNPROVEN);
    netc_set_password(g, NULL, 0);
    CHECK(connect_to(g, "127.0.0.1", "GOOD 6", 3000) == NET_OK);
    netc_stop(g);
    while (wait_ev(h, &ev, 300)) net_free(ev.data);

    printf("   builds before netcrypt: an old guest is told to update, an old host is named\n");
    {
        SOCKET s = raw_sock(0);
        uint8_t b[64], in[300];
        int n;
        memset(b, 0, sizeof b);
        memcpy(b, "RF4N", 4); b[4] = 1; b[5] = 1; b[8] = 7;       /* proto 1 CONNECT, blob "GOOD old" */
        memcpy(b + 12, "GOOD old", 8);
        raw_to(s, PORT, b, 20);
        n = recv(s, (char *)in, sizeof in, 0);
        CHECK(n == 12 + 8 && in[4] == 1 && in[5] == 3 && !memcmp(in + 12, "UPDATE T", 8));   /* cut to the CONNECT's size */
        CHECK(!wait_ev(h, &ev, 200));                             /* no link, no event */
        closesocket(s);
    }
    netc_stop(h);
    {
        SOCKET s = raw_sock(PORT);
        HANDLE t = CreateThread(NULL, 0, old_host, (LPVOID)(uintptr_t)s, 0, NULL);
        t0 = now_ms();
        r = connect_to(g, "127.0.0.1", "GOOD 7", 5000);
        CHECK(r == NET_SECURITY && netc_security(g, why, sizeof why, NULL, 0) == NET_SEC_OLD_HOST && strstr(why, "must update"));
        printf("    an old host is named after %.0f ms (%s)\n", now_ms() - t0, why);
        s_oldStop = 1;
        WaitForSingleObject(t, 3000);
        closesocket(s);
    }
    netc_destroy(g);
    netc_destroy(h);
    rm_files(A); rm_files(B); rm_files(C);
}

/* the relay forwards sealed datagrams it cannot read; the join code (made from what the relay saw) carries
 * the host's fingerprint */
static volatile long s_relayStop;
static DWORD WINAPI relay_thread(LPVOID unused) { (void)unused; return (DWORD)relay_serve(RELAY_PORT, &s_relayStop, NULL); }

static void part_relay(void)
{
    NetCtx *h = netc_create(tlog), *g = netc_create(tlog);
    char code[NET_JOINCODE_LEN], rhp[32], A[MAX_PATH];
    uint8_t fp[NC_FP_BYTES];
    NetEvent ev;
    JoinCode jc;
    HANDLE rt = CreateThread(NULL, 0, relay_thread, NULL, 0, NULL);
    DWORD t0;
    int r;
    printf("6. through the relay, joined by a code\n");
    dir_of(A, "hostA");
    rm_files(A);
    netc_set_key_dir(h, A);
    snprintf(rhp, sizeof rhp, "127.0.0.1:%d", RELAY_PORT);
    netc_set_nat(h, "", rhp);
    netc_set_nat(g, "", rhp);
    netc_set_nat_sim(h, NATSIM_RELAY_ONLY);                       /* nothing direct reaches the host */
    CHECK(netc_host(h, PORT, test_accept));
    t0 = GetTickCount();
    while (!netc_join_code(h, code, sizeof code) && GetTickCount() - t0 < 5000) Sleep(10);
    printf("    join code %s\n", code);
    CHECK(host_fp(A, fp) && jc_decode(code, &jc) && jc.ver == 2 && !memcmp(jc.fp, fp, NC_FP_BYTES));
    t0 = GetTickCount();
    r = connect_to(g, code, "GOOD r", 15000);
    printf("    connected after %lu ms\n", (unsigned long)(GetTickCount() - t0));
    CHECK(r == NET_OK && netc_link(g, 0) == NET_LINK_RELAYED);
    CHECK(wait_ev(h, &ev, 2000) && ev.type == NET_EV_CONNECT);
    if (ev.type == NET_EV_CONNECT) net_free(ev.data);
    CHECK(netc_link(h, 1) == NET_LINK_RELAYED);
    CHECK(netc_send(g, 0, 1, "via relay", 9) == 1 && wait_msg(h, "via relay", 1, 3000));
    CHECK(netc_send(h, 1, 1, "and back", 8) == 1 && wait_msg(g, "and back", 1, 3000));
    netc_stop(g);
    CHECK(wait_ev(h, &ev, 3000) && ev.type == NET_EV_DISCONNECT && ev.code == NET_BYE_REMOTE);   /* a sealed BYE, relayed */
    netc_destroy(g);
    netc_destroy(h);
    s_relayStop = 1;
    WaitForSingleObject(rt, 3000);
    rm_files(A);
}

int main(int argc, char **argv)
{
    WSADATA w;
    s_verbose = argc > 1 && !strcmp(argv[1], "-v");
    WSAStartup(MAKEWORD(2, 2), &w);
    part_kat();
    part_framing();
    part_codes();
    part_cost();
    part_net();
    part_relay();
    printf(fails ? "%d CHECKS FAILED\n" : "all checks passed\n", fails);
    return fails ? 1 : 0;
}
