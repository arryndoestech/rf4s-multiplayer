/* nat_test.c - NAT traversal offline (DESIGN.md section 4, NAT punch-through and relay; section 17).
 * Build and run: tests\build_nat_test.bat.
 *
 * Everything on 127.0.0.1: a fake STUN server (answers each binding request with the sender's own
 * address, as a real one does), the relay (relay/rf4mp_relay.c built as a library), a host and guests.
 * A router is emulated in net.c by NATSIM_FILTER (drops datagrams from addresses the socket has not
 * sent to: a port-restricted cone NAT) and NATSIM_RELAY_ONLY (nothing direct gets through: what a
 * symmetric NAT on one side and a filtering one on the other amount to). */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/net.h"
#include "../src/natproto.h"

int relay_serve(unsigned short port, volatile long *stop, void (*log)(const char *fmt, ...));

#define HOST_PORT  47801
#define STUN_PORT  47802
#define RELAY_PORT 47803

static int s_fail, s_checks;
#define CHECK(x) do { s_checks++; if (!(x)) { s_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static void tlog(const char *fmt, ...)
{
    va_list ap;
    printf("    [log] ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static void quiet(const char *fmt, ...) { (void)fmt; }

static int accept_all(int peer, const void *blob, int len, void *reply, int *replyLen)
{
    (void)peer; (void)blob; (void)len;
    memcpy(reply, "OK", 2);
    *replyLen = 2;
    return 1;
}

/* ------------------------------------------------------------------ fake STUN server */

static volatile long s_stunStop, s_stunCount;

static DWORD WINAPI stun_thread(LPVOID unused)
{
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    SOCKADDR_IN a;
    DWORD tmo = 100;
    (void)unused;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(STUN_PORT);
    if (bind(s, (SOCKADDR *)&a, sizeof a)) { printf("fake STUN: bind failed\n"); return 1; }
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    while (!s_stunStop) {
        uint8_t b[512], out[64];
        SOCKADDR_IN from;
        int fl = sizeof from, n = recvfrom(s, (char *)b, sizeof b, 0, (SOCKADDR *)&from, &fl);
        if (n == STUN_HDR && stun_is(b, n) && b[0] == 0 && b[1] == 1) {
            int m = stun_response(out, b + 8, from.sin_addr.s_addr, ntohs(from.sin_port));
            InterlockedIncrement(&s_stunCount);
            sendto(s, (const char *)out, m, 0, (SOCKADDR *)&from, sizeof from);
        }
    }
    closesocket(s);
    return 0;
}

/* ------------------------------------------------------------------ helpers */

typedef struct { NetCtx *c; char host[64]; int timeout, result; } ConnJob;

static DWORD WINAPI connect_thread(LPVOID arg)
{
    ConnJob *j = (ConnJob *)arg;
    char reply[NET_MAX_BLOB];
    int rl = sizeof reply;
    j->result = netc_connect(j->c, j->host, 0, "JOIN", 4, j->timeout, reply, &rl);
    return 0;
}

static int wait_code(NetCtx *c, int reply, char *buf, int ms)
{
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)ms) {
        if (reply ? netc_reply_code(c, buf, NET_JOINCODE_LEN) : netc_join_code(c, buf, NET_JOINCODE_LEN)) return 1;
        Sleep(10);
    }
    return 0;
}

static int wait_event(NetCtx *c, int type, NetEvent *ev, int ms)
{
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)ms) {
        while (netc_poll(c, ev)) {
            if (ev->type == type) return 1;
            net_free(ev->data);
        }
        Sleep(2);
    }
    return 0;
}

/* a reliable 300 KB message and 50 unreliable ones each way; returns 1 when all arrived intact */
static int exchange(NetCtx *h, NetCtx *g, int gpeer)
{
    static uint8_t big[300000];
    NetEvent ev;
    int i, gotBig = 0, unrel = 0;
    DWORD t0 = GetTickCount();
    for (i = 0; i < (int)sizeof big; i++) big[i] = (uint8_t)(i * 7 + 3);
    if (netc_send(g, 0, 1, big, sizeof big) != 1) return 0;
    for (i = 0; i < 50; i++) { netc_send(h, gpeer, 0, "unrel", 5); Sleep(1); }
    while (GetTickCount() - t0 < 10000 && !(gotBig && unrel >= 25)) {
        if (netc_poll(h, &ev)) {
            if (ev.type == NET_EV_MSG && ev.reliable && ev.len == (int)sizeof big && !memcmp(ev.data, big, sizeof big)) gotBig = 1;
            net_free(ev.data);
        } else if (netc_poll(g, &ev)) {
            if (ev.type == NET_EV_MSG && !ev.reliable && ev.len == 5) unrel++;
            net_free(ev.data);
        } else Sleep(2);
    }
    return gotBig && unrel >= 25;   /* unreliable: most, not all */
}

/* ------------------------------------------------------------------ tests */

static void test_codes(void)
{
    JoinCode a, b;
    char t[JC_TEXTLEN], u[JC_TEXTLEN];
    uint8_t req[64], resp[64], tx[12];
    uint32_t ip;
    uint16_t port, chan;
    int i, type, bad = 0;
    printf("1. join codes, STUN and relay formats\n");
    memset(&a, 0, sizeof a);   /* netcrypt: a host code also carries the host key's fingerprint (zero here) */
    a.kind = JC_HOST;
    a.ip = inet_addr("203.0.113.77");
    a.port = 47774;
    a.session = 0xDEADBEEF;
    jc_encode(&a, t);
    printf("    code %s\n", t);
    CHECK(strlen(t) == 41 && t[6] == '-' && t[13] == '-' && t[34] == '-');   /* netcrypt: version 2, six groups of six */
    CHECK(jc_decode(t, &b) && b.kind == JC_HOST && b.ip == a.ip && b.port == a.port && b.session == a.session);
    CHECK(netc_is_join_code(t));
    for (i = 0; t[i]; i++) u[i] = (char)(t[i] >= 'A' && t[i] <= 'Z' ? t[i] + 32 : t[i]);
    u[i] = 0;
    CHECK(jc_decode(u, &b) && b.session == a.session);        /* lower case */
    strcpy(u, t);
    for (i = 0; u[i]; i++) if (u[i] == '0') u[i] = 'O';
    CHECK(jc_decode(u, &b) && b.ip == a.ip);                  /* O read as 0 */
    for (i = 0; i < 41; i++) {                                /* every single-character typo is caught */
        int k;
        if (t[i] == '-') continue;
        for (k = 0; k < 32; k++) {
            static const char A[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
            strcpy(u, t);
            if (u[i] == A[k]) continue;
            u[i] = A[k];
            if (jc_decode(u, &b)) bad++;
        }
    }
    printf("    single-character typos accepted: %d of %d\n", bad, 36 * 31);
    CHECK(bad < 8);                                           /* 8-bit check byte: about 1 in 256 */
    CHECK(!jc_decode("12345-12345", &b));
    CHECK(!jc_decode("127.0.0.1", &b) && !netc_is_join_code("localhost"));
    a.kind = JC_REPLY;
    jc_encode(&a, t);
    CHECK(jc_decode(t, &b) && b.kind == JC_REPLY && !netc_is_join_code(t));

    for (i = 0; i < 12; i++) tx[i] = (uint8_t)(i * 17 + 1);
    CHECK(stun_request(req, tx) == 20 && stun_is(req, 20) && req[0] == 0 && req[1] == 1);
    i = stun_response(resp, tx, inet_addr("192.0.2.1"), 32853);
    CHECK(stun_parse(resp, i, tx, &ip, &port) && ip == inet_addr("192.0.2.1") && port == 32853);
    /* XOR-MAPPED-ADDRESS bytes of RFC 5769 2.2 (192.0.2.1:32853): port 0xA147, address 0xE112A643 */
    CHECK(resp[26] == 0xA1 && resp[27] == 0x47 && resp[28] == 0xE1 && resp[29] == 0x12 && resp[30] == 0xA6 && resp[31] == 0x43);
    tx[0] ^= 1;
    CHECK(!stun_parse(resp, i, tx, &ip, &port));              /* another transaction */
    tx[0] ^= 1;
    CHECK(!stun_parse(resp, 25, tx, &ip, &port));             /* truncated */
    {   /* a plain MAPPED-ADDRESS (old servers), after an unknown attribute */
        uint8_t m[48] = { 0x01, 0x01, 0, 20, 0x21, 0x12, 0xA4, 0x42 };
        memcpy(m + 8, tx, 12);
        m[20] = 0x80; m[21] = 0x22; m[22] = 0; m[23] = 4; m[24] = 'a'; m[25] = 'b'; m[26] = 'c'; m[27] = 'd';
        m[28] = 0; m[29] = 1; m[30] = 0; m[31] = 8; m[32] = 0; m[33] = 1; m[34] = 0x12; m[35] = 0x34;
        m[36] = 10; m[37] = 1; m[38] = 2; m[39] = 3;
        CHECK(stun_parse(m, 40, tx, &ip, &port) && port == 0x1234 && ip == inet_addr("10.1.2.3"));
    }
    i = rly_put(req, R_DATA, 513, 0x01020304);
    CHECK(i == RLY_HDR && rly_get(req, i, &type, &chan, &a.session) && type == R_DATA && chan == 513 && a.session == 0x01020304);
    req[4] = 9;
    CHECK(!rly_get(req, i, &type, &chan, &a.session));
    {
        char name[64];
        CHECK(natp_split("stun.example.org:19302", name, sizeof name, &port, 3478) && !strcmp(name, "stun.example.org") && port == 19302);
        CHECK(natp_split("relay.example.org", name, sizeof name, &port, 47775) && port == 47775);
        CHECK(!natp_split("", name, sizeof name, &port, 1) && !natp_split("x:99999", name, sizeof name, &port, 1));
    }
}

static char s_stunHP[32], s_relayHP[32];

static void test_punch(void)
{
    NetCtx *h = netc_create(tlog), *g = netc_create(tlog);
    char code[NET_JOINCODE_LEN], rcode[NET_JOINCODE_LEN], msg[160], line[200];
    ConnJob job;
    HANDLE t;
    NetEvent ev;
    JoinCode jc;
    printf("2. hole punching: the host's router drops the guest until the host punches to its reply code\n");
    netc_set_nat(h, s_stunHP, "");
    netc_set_nat(g, s_stunHP, "");
    netc_set_nat_sim(h, NATSIM_FILTER);
    CHECK(netc_host(h, HOST_PORT, accept_all));
    CHECK(wait_code(h, 0, code, 3000));
    printf("    host's join code %s\n", code);
    CHECK(jc_decode(code, &jc) && jc.kind == JC_HOST && jc.ip == htonl(INADDR_LOOPBACK) && jc.port == HOST_PORT);
    CHECK(netc_nat_line(h, line, sizeof line));
    printf("    host: %s\n", line);
    CHECK(!netc_punch(h, code, msg, sizeof msg));             /* the join code is not a reply code */
    printf("    %s\n", msg);
    CHECK(!netc_punch(h, "ABCDE", msg, sizeof msg));

    memset(&job, 0, sizeof job);
    job.c = g;
    strcpy(job.host, code);
    job.timeout = 15000;
    job.result = 99;
    t = CreateThread(NULL, 0, connect_thread, &job, 0, NULL);
    CHECK(wait_code(g, 1, rcode, 3000));
    printf("    guest's reply code %s\n", rcode);
    Sleep(1000);
    CHECK(job.result == 99 && !netc_peer_connected(h, 1));   /* the router drops the CONNECTs */
    CHECK(netc_nat_line(g, line, sizeof line));
    printf("    guest: %s\n", line);
    {   /* a reply code for another session is refused */
        JoinCode r;
        char other[NET_JOINCODE_LEN];
        CHECK(jc_decode(rcode, &r));
        r.session ^= 1;
        jc_encode(&r, other);
        CHECK(!netc_punch(h, other, msg, sizeof msg));
        printf("    %s\n", msg);
    }
    CHECK(netc_punch(h, rcode, msg, sizeof msg));
    printf("    %s\n", msg);
    WaitForSingleObject(t, 16000);
    CloseHandle(t);
    CHECK(job.result == NET_OK);
    CHECK(wait_event(h, NET_EV_CONNECT, &ev, 2000));
    if (ev.type == NET_EV_CONNECT) net_free(ev.data);
    CHECK(netc_link(h, 1) == NET_LINK_PUNCHED);
    CHECK(netc_link(g, 0) == NET_LINK_PUNCHED);
    CHECK(exchange(h, g, 1));
    netc_destroy(g);
    netc_destroy(h);
}

static void test_relay(void)
{
    NetCtx *h = netc_create(tlog), *g = netc_create(tlog), *g2 = netc_create(tlog);
    char code[NET_JOINCODE_LEN], line[200];
    ConnJob job;
    HANDLE t;
    NetEvent ev;
    DWORD t0;
    printf("3. relay: no direct datagram reaches the host; the guest falls back to the relay\n");
    netc_set_nat(h, s_stunHP, s_relayHP);
    netc_set_nat(g, s_stunHP, s_relayHP);
    netc_set_nat_sim(h, NATSIM_RELAY_ONLY);
    CHECK(netc_host(h, HOST_PORT, accept_all));
    CHECK(wait_code(h, 0, code, 3000));
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 3000 && !(netc_nat_line(h, line, sizeof line) && strstr(line, "registered"))) Sleep(10);
    printf("    host: %s\n", line);
    CHECK(strstr(line, "registered") != NULL);
    memset(&job, 0, sizeof job);
    job.c = g;
    strcpy(job.host, code);
    job.timeout = 15000;
    t0 = GetTickCount();
    t = CreateThread(NULL, 0, connect_thread, &job, 0, NULL);
    WaitForSingleObject(t, 16000);
    CloseHandle(t);
    printf("    connected after %lu ms\n", (unsigned long)(GetTickCount() - t0));
    CHECK(job.result == NET_OK);
    CHECK(wait_event(h, NET_EV_CONNECT, &ev, 2000));
    if (ev.type == NET_EV_CONNECT) net_free(ev.data);
    CHECK(netc_link(h, 1) == NET_LINK_RELAYED);
    CHECK(netc_link(g, 0) == NET_LINK_RELAYED);
    netc_nat_line(g, line, sizeof line);
    printf("    guest: %s\n", line);
    CHECK(exchange(h, g, 1));

    printf("4. relay as rendezvous: the host's router filters, the relay names the guest, the host punches (no reply code)\n");
    netc_set_nat_sim(h, NATSIM_FILTER);
    netc_set_nat(g2, "", s_relayHP);                          /* no STUN on this guest */
    job.c = g2;
    job.result = 99;
    t = CreateThread(NULL, 0, connect_thread, &job, 0, NULL);
    WaitForSingleObject(t, 16000);
    CloseHandle(t);
    CHECK(job.result == NET_OK);
    CHECK(netc_link(g2, 0) == NET_LINK_PUNCHED);
    CHECK(wait_event(h, NET_EV_CONNECT, &ev, 2000));
    if (ev.type == NET_EV_CONNECT) net_free(ev.data);
    CHECK(netc_link(h, 2) == NET_LINK_PUNCHED);

    printf("4b. the punched path dies (both routers now drop it): the guest asks the relay, the link goes on through it\n");
    netc_set_nat_sim(h, NATSIM_RELAY_ONLY);
    netc_set_nat_sim(g2, NATSIM_RELAY_ONLY);
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 15000 && !(netc_link(g2, 0) == NET_LINK_RELAYED && netc_link(h, 2) == NET_LINK_RELAYED)) Sleep(20);
    printf("    relayed after %lu ms (guest quiet %d ms)\n", (unsigned long)(GetTickCount() - t0), netc_quiet_ms(g2, 0));
    CHECK(netc_link(g2, 0) == NET_LINK_RELAYED && netc_link(h, 2) == NET_LINK_RELAYED);
    CHECK(netc_peer_connected(h, 2) && netc_peer_connected(g2, 0));
    CHECK(exchange(h, g2, 2));
    netc_set_nat_sim(g2, 0);

    printf("5. a relayed guest leaves: the host gets its BYE through the relay\n");
    netc_stop(g);
    CHECK(wait_event(h, NET_EV_DISCONNECT, &ev, 3000) && ev.peer == 1 && ev.code == NET_BYE_REMOTE);
    netc_destroy(g2);
    netc_destroy(g);
    netc_destroy(h);
}

static void test_plain(void)
{
    NetCtx *h = netc_create(quiet), *g = netc_create(tlog);
    char reply[NET_MAX_BLOB], line[200];
    int rl = sizeof reply;
    long before;
    printf("6. a plain address never asks the STUN server; STUN off = no join code\n");
    netc_set_nat(h, "", "");
    netc_set_nat(g, s_stunHP, s_relayHP);
    CHECK(netc_host(h, HOST_PORT, accept_all));
    before = s_stunCount;
    CHECK(netc_connect(g, "127.0.0.1", HOST_PORT, "JOIN", 4, 3000, reply, &rl) == NET_OK);
    Sleep(300);
    CHECK(s_stunCount == before);
    CHECK(netc_link(g, 0) == NET_LINK_DIRECT && !netc_nat_line(g, line, sizeof line));
    CHECK(!netc_join_code(h, line, sizeof line));
    CHECK(netc_nat_line(h, line, sizeof line) && strstr(line, "off"));
    printf("    host: %s\n", line);
    netc_destroy(g);
    netc_destroy(h);
}

static volatile long s_relayStop;
static DWORD WINAPI relay_thread(LPVOID unused) { (void)unused; return (DWORD)relay_serve(RELAY_PORT, &s_relayStop, tlog); }

int main(void)
{
    WSADATA w;
    HANDLE st, rt;
    WSAStartup(MAKEWORD(2, 2), &w);
    snprintf(s_stunHP, sizeof s_stunHP, "127.0.0.1:%d", STUN_PORT);
    snprintf(s_relayHP, sizeof s_relayHP, "127.0.0.1:%d", RELAY_PORT);
    st = CreateThread(NULL, 0, stun_thread, NULL, 0, NULL);
    rt = CreateThread(NULL, 0, relay_thread, NULL, 0, NULL);
    Sleep(100);
    test_codes();
    test_punch();
    test_relay();
    test_plain();
    s_stunStop = s_relayStop = 1;
    WaitForSingleObject(st, 2000);
    WaitForSingleObject(rt, 3000);
    printf("\n%d checks, %d failed\n", s_checks, s_fail);
    printf(s_fail ? "FAILED\n" : "ALL PASSED\n");
    return s_fail ? 1 : 0;
}
