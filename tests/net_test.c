/* net.c unit test: host and guests as separate contexts in one process, over 127.0.0.1.
 * Build + run: tests\build_net_test.bat. Exit code 0 = every check passed. */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/net.h"

#define PORT 47791

static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); fails++; } } while (0)

static void tlog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("    [log] ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static int test_accept(int peer, const void *blob, int len, void *reply, int *replyLen)
{
    if (len >= 4 && !memcmp(blob, "GOOD", 4)) { *replyLen = sprintf((char *)reply, "WELCOME %d", peer); return 1; }
    *replyLen = sprintf((char *)reply, "NOPE");
    return 0;
}

/* Section 11: a host that keeps each link's player id ("ID x") and drops an older link of the same
 * player, as mp.c's accept_guest does (also when called with peer -1: every slot taken). */
static NetCtx  *s_dupHost;
static char     s_dupId[NET_MAX_PEERS];
static int dup_accept(int peer, const void *blob, int len, void *reply, int *replyLen)
{
    const char *b = (const char *)blob;
    int j;
    if (len < 4 || memcmp(b, "ID ", 3)) return 0;
    for (j = 1; j < NET_MAX_PEERS; j++)
        if (j != peer && s_dupId[j] == b[3] && netc_drop(s_dupHost, j, NET_BYE_REPLACED)) s_dupId[j] = 0;
    if (peer < 1) return 0;
    s_dupId[peer] = b[3];
    *replyLen = sprintf((char *)reply, "SLOT %d", peer);
    return 1;
}

static int dup_connect(NetCtx *g, const char *blob)   /* the slot it got, 0 = refused */
{
    char reply[NET_MAX_BLOB];
    int rlen = sizeof reply;
    if (netc_connect(g, "127.0.0.1", PORT + 1, blob, (int)strlen(blob), 3000, reply, &rlen) != NET_OK) return 0;
    return netc_my_id(g);
}

/* Next event of any type within ms; 0 on timeout. */
static int wait_ev(NetCtx *c, NetEvent *ev, int ms)
{
    DWORD t0 = GetTickCount();
    do {
        if (netc_poll(c, ev)) return 1;
        Sleep(1);
    } while (GetTickCount() - t0 < (DWORD)ms);
    return 0;
}

static int queue_empty(NetCtx *c)
{
    NetEvent ev;
    if (!netc_poll(c, &ev)) return 1;
    printf("    unexpected event type %d peer %d\n", ev.type, ev.peer);
    net_free(ev.data);
    return 0;
}

/* ---- message streams: message i = u32 i + pattern bytes; one of them may be big */

static uint32_t msg_len(int i, int bigIdx, uint32_t bigSize) { return i == bigIdx ? bigSize : 4 + i % 61; }
static uint8_t  msg_byte(int i, uint32_t k) { return (uint8_t)(i * 31 + k * 7 + (k >> 9)); }

static void send_stream(NetCtx *tx, int peer, int count, int bigIdx, uint32_t bigSize, int withUnrel)
{
    uint8_t *b = (uint8_t *)malloc(bigSize > 64 ? bigSize : 64);
    int i;
    for (i = 0; i < count; i++) {
        uint32_t k, n = msg_len(i, bigIdx, bigSize);
        memcpy(b, &i, 4);
        for (k = 4; k < n; k++) b[k] = msg_byte(i, k);
        CHECK(netc_send(tx, peer, 1, b, (int)n) == 1);
        if (withUnrel && i % 10 == 0) netc_send(tx, peer, 0, "unrel", 5);
    }
    free(b);
}

typedef struct { NetCtx *rx; int count, bigIdx, next, bad, unrel; uint32_t bigSize; } Sink;

static void sink_pump(Sink *s)
{
    NetEvent ev;
    while (s->next < s->count && netc_poll(s->rx, &ev)) {
        if (ev.type == NET_EV_MSG && !ev.reliable) { s->unrel++; net_free(ev.data); continue; }
        if (ev.type != NET_EV_MSG) {
            if (s->bad++ < 5) printf("    unexpected event type %d\n", ev.type);
        } else {
            int i;
            uint32_t k, n = msg_len(s->next, s->bigIdx, s->bigSize);
            memcpy(&i, ev.data, 4);
            if (i != s->next || (uint32_t)ev.len != n) {
                if (s->bad++ < 5) printf("    got msg %d len %d, expected %d len %u\n", i, ev.len, s->next, n);
            } else {
                for (k = 4; k < n && ev.data[k] == msg_byte(i, k); k++) ;
                if (k < n && s->bad++ < 5) printf("    msg %d corrupt at byte %u\n", i, k);
            }
            s->next++;
        }
        net_free(ev.data);
    }
}

/* Pumps the sinks until all have their messages or ms pass. Returns 1 if all arrived intact. */
static int run_sinks(Sink *s, int n, int ms)
{
    DWORD t0 = GetTickCount();
    for (;;) {
        int i, done = 1;
        for (i = 0; i < n; i++) { sink_pump(&s[i]); if (s[i].next < s[i].count) done = 0; }
        if (done) break;
        if (GetTickCount() - t0 > (DWORD)ms) { printf("    timeout\n"); break; }
        Sleep(1);
    }
    {
        int i, ok = 1;
        for (i = 0; i < n; i++) {
            if (s[i].next != s[i].count || s[i].bad) ok = 0;
            printf("    sink %d: %d/%d messages, %d bad, %d unreliable\n", i, s[i].next, s[i].count, s[i].bad, s[i].unrel);
        }
        return ok;
    }
}

static void print_stats(const char *name, NetCtx *c, int peer)
{
    NetStats st;
    if (netc_stats(c, peer, &st))
        printf("    %s->%d: %llu pkts %llu bytes sent, %llu resends, rtt %d ms, cwnd %d\n", name, peer,
               st.pktsSent, st.bytesSent, st.resends, st.rttMs, st.cwnd);
}

static int connect_guest(NetCtx *g, const char *blob, int expectId)
{
    char reply[NET_MAX_BLOB + 1], want[32];
    int rlen = NET_MAX_BLOB, r = netc_connect(g, "127.0.0.1", PORT, blob, (int)strlen(blob), 3000, reply, &rlen);
    sprintf(want, "WELCOME %d", expectId);
    CHECK(r == NET_OK);
    CHECK(rlen == (int)strlen(want) && !memcmp(reply, want, rlen));
    CHECK(netc_my_id(g) == expectId);
    return r == NET_OK;
}

int main(void)
{
    NetCtx *h = netc_create(tlog), *g[4];
    NetEvent ev;
    char reply[NET_MAX_BLOB];
    int i, r, rlen;
    DWORD t0;
    for (i = 0; i < 4; i++) g[i] = netc_create(tlog);

    printf("1. handshake + accept blob\n");
    CHECK(netc_host(h, PORT, test_accept));
    CHECK(!netc_host(h, PORT, test_accept));            /* already running */
    connect_guest(g[0], "GOOD guest A", 1);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 1
          && ev.len == 12 && !memcmp(ev.data, "GOOD guest A", 12));
    net_free(ev.data);
    CHECK(wait_ev(g[0], &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 0
          && ev.len == 9 && !memcmp(ev.data, "WELCOME 1", 9));
    net_free(ev.data);
    CHECK(netc_peer_connected(h, 1) && netc_peer_connected(g[0], 0));

    printf("2. rejection (and hostname lookup)\n");
    rlen = sizeof reply;
    r = netc_connect(g[1], "localhost", PORT, "BAD", 3, 3000, reply, &rlen);
    CHECK(r == NET_REJECTED);
    CHECK(rlen == 4 && !memcmp(reply, "NOPE", 4));
    CHECK(netc_my_id(g[1]) == -1);
    rlen = sizeof reply;
    CHECK(netc_connect(g[1], "127.0.0.1", PORT + 1, "GOOD", 4, 600, reply, &rlen) == NET_TIMEOUT);
    Sleep(50);
    CHECK(queue_empty(h) && queue_empty(g[1]));

    printf("3. unreliable\n");
    {
        uint8_t b[NET_MAX_UNREL + 1];
        int got[2] = { 0, 0 }, ok = 1;
        memset(b, 0xAB, sizeof b);
        CHECK(netc_send(g[0], 0, 0, b, NET_MAX_UNREL + 1) == 0);   /* too big */
        for (i = 0; i < 200; i++) {
            b[0] = (uint8_t)i;
            netc_send(g[0], 0, 0, b, NET_MAX_UNREL);
            netc_send(h, 1, 0, b, 100);
            if (i % 50 == 49) Sleep(5);
        }
        t0 = GetTickCount();
        while (GetTickCount() - t0 < 1000 && (got[0] < 200 || got[1] < 200)) {
            if (netc_poll(h, &ev)) {
                if (ev.type != NET_EV_MSG || ev.reliable || ev.peer != 1 || ev.len != NET_MAX_UNREL || ev.data[1] != 0xAB) ok = 0;
                got[0]++;
                net_free(ev.data);
            } else if (netc_poll(g[0], &ev)) {
                if (ev.type != NET_EV_MSG || ev.reliable || ev.peer != 0 || ev.len != 100) ok = 0;
                got[1]++;
                net_free(ev.data);
            } else Sleep(1);
        }
        printf("    host got %d/200, guest got %d/200\n", got[0], got[1]);
        CHECK(ok && got[0] == 200 && got[1] == 200);
    }

    printf("4. reliable order, 10000 small messages each way\n");
    {
        Sink s[2] = { { 0 } };
        s[0].rx = h;    s[0].count = 10000; s[0].bigIdx = -1;
        s[1].rx = g[0]; s[1].count = 10000; s[1].bigIdx = -1;
        t0 = GetTickCount();
        send_stream(g[0], 0, 10000, -1, 0, 0);
        send_stream(h, 1, 10000, -1, 0, 0);
        CHECK(run_sinks(s, 2, 20000));
        printf("    %lu ms\n", GetTickCount() - t0);
    }

    printf("5. 4 MB message\n");
    {
        Sink s[1] = { { 0 } };
        s[0].rx = h; s[0].count = 3; s[0].bigIdx = 1; s[0].bigSize = 4 << 20;
        t0 = GetTickCount();
        send_stream(g[0], 0, 3, 1, 4 << 20, 0);
        CHECK(run_sinks(s, 1, 20000));
        printf("    %lu ms\n", GetTickCount() - t0);
        print_stats("guest", g[0], 0);
    }

    printf("6. 20%% loss + reordering both ways: 3000 messages with a 2 MB one in the middle\n");
    {
        Sink s[2] = { { 0 } };
        netc_set_sim(h, 20, 0, 4);
        netc_set_sim(g[0], 20, 0, 4);
        s[0].rx = h;    s[0].count = 3000; s[0].bigIdx = 1500; s[0].bigSize = 2 << 20;
        s[1].rx = g[0]; s[1].count = 3000; s[1].bigIdx = 1500; s[1].bigSize = 2 << 20;
        t0 = GetTickCount();
        send_stream(g[0], 0, 3000, 1500, 2 << 20, 1);
        send_stream(h, 1, 3000, 1500, 2 << 20, 1);
        CHECK(run_sinks(s, 2, 60000));
        printf("    %lu ms\n", GetTickCount() - t0);
        CHECK(s[0].unrel > 150 && s[0].unrel < 300);    /* ~80% of 300 */
        print_stats("host", h, 1);
        print_stats("guest", g[0], 0);
        netc_set_sim(h, 0, 0, 0);
        netc_set_sim(g[0], 0, 0, 0);
        Sleep(100);
        while (netc_poll(h, &ev)) net_free(ev.data);    /* stragglers on the unreliable channel */
        while (netc_poll(g[0], &ev)) net_free(ev.data);
    }

    printf("7. throughput at 100 ms RTT: 1 MB clean, then 1 MB with 1%% loss\n");
    {
        int pass;
        for (pass = 0; pass < 2; pass++) {
            Sink s[1] = { { 0 } };
            DWORD ms;
            netc_set_sim(h, pass, 50, 0);
            netc_set_sim(g[0], pass, 50, 0);
            Sleep(1000);                                 /* pings learn the new RTT, as on a real link */
            s[0].rx = g[0]; s[0].count = 1; s[0].bigIdx = 0; s[0].bigSize = 1 << 20;
            t0 = GetTickCount();
            send_stream(h, 1, 1, 0, 1 << 20, 0);
            CHECK(run_sinks(s, 1, 30000));
            ms = GetTickCount() - t0;
            printf("    %lu ms\n", ms);
            CHECK(ms < (DWORD)(pass ? 8000 : 4000));
            print_stats("host", h, 1);
        }
        netc_set_sim(h, 0, 0, 0);
        netc_set_sim(g[0], 0, 0, 0);
        printf("    rtt host->1 = %d ms\n", netc_rtt_ms(h, 1));
    }

    printf("7b. link statistics (netsave): pings, pongs, round trips, the window\n");
    {
        NetStats st;
        netc_set_sim(h, 20, 50, 0);                      /* 100 ms round trip, ~36 % of round trips lost */
        netc_set_sim(g[0], 20, 50, 0);
        Sleep(4000);
        CHECK(netc_stats(h, 1, &st));
        printf("    pings %llu pongs %llu (window %d ms: %llu / %llu), rtt last %d avg %d, quiet %d ms, up %d ms\n",
               (unsigned long long)st.pingsSent, (unsigned long long)st.pongsRecv, st.winMs,
               (unsigned long long)st.winPings, (unsigned long long)st.winPongs, st.lastRttMs, st.avgRttMs, st.quietMs, st.upMs);
        CHECK(st.winMs >= 3000 && st.winMs <= (NET_STATS_WINDOW_S + 1) * 1000);
        CHECK(st.winPings >= 10 && st.winPongs < st.winPings && st.winPongs > 0);
        CHECK(st.lastRttMs >= 90 && st.avgRttMs > 0);
        CHECK(st.quietMs >= 0 && st.upMs > 4000 && st.pingsSent >= st.winPings);
        CHECK(!netc_stats(h, 3, &st) && st.winPings == 0);   /* no such peer: zeroed */
        netc_set_sim(h, 0, 0, 0);
        netc_set_sim(g[0], 0, 0, 0);
        Sleep(300);
    }

    printf("8. frozen game thread keeps the link; silent peer times out\n");
    netc_set_timeout(h, 1000);
    netc_set_timeout(g[0], 1000);
    Sleep(3000);                                         /* nobody polls: like a window drag */
    CHECK(netc_peer_connected(h, 1) && netc_peer_connected(g[0], 0));
    CHECK(queue_empty(h) && queue_empty(g[0]));
    netc_set_sim(g[0], 100, 0, 0);                       /* guest goes silent */
    t0 = GetTickCount();
    CHECK(wait_ev(h, &ev, 3000) && ev.type == NET_EV_DISCONNECT && ev.peer == 1 && ev.code == NET_BYE_TIMEOUT);
    printf("    host noticed after %lu ms\n", GetTickCount() - t0);
    CHECK(wait_ev(g[0], &ev, 1000) && ev.type == NET_EV_DISCONNECT && ev.peer == 0 && ev.code == NET_BYE_REMOTE);
    CHECK(!netc_peer_connected(h, 1) && !netc_peer_connected(g[0], 0));
    netc_stop(g[0]);
    netc_set_sim(g[0], 0, 0, 0);
    netc_set_timeout(h, 0);

    printf("8b. short drops: 2 s of silence both ways keeps the link and its queued data; a new port is followed\n");
    connect_guest(g[0], "GOOD 1", 1);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 1);
    net_free(ev.data);
    CHECK(wait_ev(g[0], &ev, 1000) && ev.type == NET_EV_CONNECT);
    net_free(ev.data);
    netc_set_timeout(h, 4000);
    netc_set_timeout(g[0], 4000);
    CHECK(netc_timeout_ms(h) == 4000);
    CHECK(netc_quiet_ms(h, 1) >= 0 && netc_quiet_ms(h, 1) < 1000 && netc_quiet_ms(h, 2) == -1);
    {
        Sink s[2] = { { 0 } };
        netc_set_sim(h, 100, 0, 0);                      /* the link goes dead both ways (a Wi-Fi blip) */
        netc_set_sim(g[0], 100, 0, 0);
        send_stream(h, 1, 50, 7, 30000, 1);              /* queued and sent into the void meanwhile */
        send_stream(g[0], 0, 50, 7, 30000, 1);
        Sleep(2000);
        printf("    quiet: host %d ms, guest %d ms\n", netc_quiet_ms(h, 1), netc_quiet_ms(g[0], 0));
        CHECK(netc_quiet_ms(h, 1) >= 1500 && netc_quiet_ms(g[0], 0) >= 1500);
        CHECK(netc_peer_connected(h, 1) && netc_peer_connected(g[0], 0));
        netc_set_sim(h, 0, 0, 0);
        netc_set_sim(g[0], 0, 0, 0);
        s[0].rx = g[0]; s[0].count = 50; s[0].bigIdx = 7; s[0].bigSize = 30000;
        s[1].rx = h;    s[1].count = 50; s[1].bigIdx = 7; s[1].bigSize = 30000;
        t0 = GetTickCount();
        CHECK(run_sinks(s, 2, 8000));                    /* everything queued arrives, in order, no disconnect */
        printf("    resumed in %lu ms\n", GetTickCount() - t0);
        CHECK(netc_quiet_ms(h, 1) < 1000 && netc_quiet_ms(g[0], 0) < 1000);
    }
    {
        Sink s[2] = { { 0 } };
        CHECK(netc_test_rebind(g[0]));                   /* the guest's router maps it to a new port */
        send_stream(h, 1, 20, -1, 0, 0);
        send_stream(g[0], 0, 20, -1, 0, 0);
        s[0].rx = g[0]; s[0].count = 20; s[0].bigIdx = -1;
        s[1].rx = h;    s[1].count = 20; s[1].bigIdx = -1;
        CHECK(run_sinks(s, 2, 5000));                    /* the host follows the link to the new port by its token */
        CHECK(netc_peer_connected(h, 1) && netc_peer_connected(g[0], 0));
    }
    netc_stop(g[0]);                                     /* its BYE comes from the new port */
    CHECK(wait_ev(h, &ev, 2000) && ev.type == NET_EV_DISCONNECT && ev.peer == 1 && ev.code == NET_BYE_REMOTE);
    netc_set_timeout(h, 0);
    netc_set_timeout(g[0], 0);

    printf("8c. a drop longer than the timeout ends the link on both sides\n");
    connect_guest(g[0], "GOOD 1", 1);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 1);
    net_free(ev.data);
    CHECK(wait_ev(g[0], &ev, 1000) && ev.type == NET_EV_CONNECT);
    net_free(ev.data);
    netc_set_timeout(h, 1500);
    netc_set_timeout(g[0], 1500);
    netc_set_sim(h, 100, 0, 0);
    netc_set_sim(g[0], 100, 0, 0);
    CHECK(wait_ev(h, &ev, 4000) && ev.type == NET_EV_DISCONNECT && ev.peer == 1 && ev.code == NET_BYE_TIMEOUT);
    CHECK(wait_ev(g[0], &ev, 4000) && ev.type == NET_EV_DISCONNECT && ev.peer == 0 && ev.code == NET_BYE_TIMEOUT);
    netc_set_sim(h, 0, 0, 0);
    netc_set_sim(g[0], 0, 0, 0);
    Sleep(300);
    CHECK(queue_empty(h));                               /* the guest's late datagrams start nothing */
    netc_stop(g[0]);
    netc_set_timeout(h, 0);
    netc_set_timeout(g[0], 0);

    printf("9. three guests, a fourth turned away, broadcast, leave + rejoin\n");
    connect_guest(g[0], "GOOD 1", 1);
    connect_guest(g[1], "GOOD 2", 2);
    connect_guest(g[2], "GOOD 3", 3);
    rlen = sizeof reply;
    CHECK(netc_connect(g[3], "127.0.0.1", PORT, "GOOD 4", 6, 3000, reply, &rlen) == NET_FULL);
    for (i = 1; i <= 3; i++) {
        CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == i && ev.data[5] == '0' + i);
        net_free(ev.data);
        CHECK(wait_ev(g[i - 1], &ev, 1000) && ev.type == NET_EV_CONNECT);
        net_free(ev.data);
    }
    CHECK(netc_send(h, -1, 1, "hello all", 9) == 3);
    CHECK(netc_send(h, -1, 0, "unrel all", 9) == 3);
    for (i = 0; i < 3; i++) {
        char m[2] = { (char)('1' + i), 0 };
        int got = 0, k;
        netc_send(g[i], -1, 1, m, 1);
        for (k = 0; k < 2 && wait_ev(g[i], &ev, 1000); k++) {
            if (ev.type == NET_EV_MSG && ev.len == 9 && !memcmp(ev.data, ev.reliable ? "hello all" : "unrel all", 9)) got++;
            net_free(ev.data);
        }
        CHECK(got == 2);
    }
    {
        int seen = 0, k;
        char buf[16];
        for (k = 0; k < 3; k++) {
            int peer = -1, n;
            t0 = GetTickCount();
            while ((n = netc_recv(h, &peer, buf, sizeof buf)) == 0 && GetTickCount() - t0 < 1000) Sleep(1);
            if (n == 1 && buf[0] == '0' + peer) seen |= 1 << peer;
        }
        CHECK(seen == 0xE);
    }
    netc_stop(g[1]);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_DISCONNECT && ev.peer == 2 && ev.code == NET_BYE_REMOTE);
    connect_guest(g[3], "GOOD 4", 2);
    CHECK(wait_ev(h, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 2);
    net_free(ev.data);
    CHECK(wait_ev(g[3], &ev, 1000) && ev.type == NET_EV_CONNECT);
    net_free(ev.data);
    {
        /* recv convenience: too-big stays queued, then fits */
        char tiny[4], big[64];
        int peer;
        netc_send(g[3], 0, 1, "0123456789", 10);
        t0 = GetTickCount();
        while ((r = netc_recv(h, &peer, tiny, sizeof tiny)) == 0 && GetTickCount() - t0 < 1000) Sleep(1);
        CHECK(r == NET_RECV_TOOBIG && peer == 2);
        CHECK(netc_recv(h, &peer, big, sizeof big) == 10 && peer == 2 && !memcmp(big, "0123456789", 10));
    }

    printf("10. shutdown\n");
    netc_stop(h);
    for (i = 0; i < 4; i++) {
        if (i != 1) CHECK(wait_ev(g[i], &ev, 1000) && ev.type == NET_EV_DISCONNECT && ev.code == NET_BYE_REMOTE);
        netc_destroy(g[i]);
    }
    netc_destroy(h);

    printf("11. netc_drop; a restarted player replaces its old link, also in a full session\n");
    {   /* blob "ID x": the player's identity, as mp.c's accept_guest keeps the guest id of each link */
        NetCtx *d = netc_create(tlog), *gg[5];
        for (i = 0; i < 5; i++) gg[i] = netc_create(tlog);
        s_dupHost = d;
        memset(s_dupId, 0, sizeof s_dupId);
        CHECK(netc_host(d, PORT + 1, dup_accept));
        CHECK(!netc_drop(d, 1, NET_BYE_REPLACED));                 /* nobody there */
        CHECK(dup_connect(gg[0], "ID A") == 1);
        CHECK(dup_connect(gg[1], "ID B") == 2);
        for (i = 1; i <= 2; i++) { CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == i); net_free(ev.data); }
        /* the host drops player 2 itself: both sides get the DISCONNECT, the host's with its reason */
        CHECK(netc_drop(d, 2, NET_BYE_REPLACED));
        CHECK(!netc_peer_connected(d, 2));
        CHECK(!netc_drop(d, 2, NET_BYE_REPLACED));                 /* already gone */
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_DISCONNECT && ev.peer == 2 && ev.code == NET_BYE_REPLACED);
        CHECK(wait_ev(gg[1], &ev, 1000) && ev.type == NET_EV_CONNECT); net_free(ev.data);
        CHECK(wait_ev(gg[1], &ev, 2000) && ev.type == NET_EV_DISCONNECT && ev.peer == 0);
        netc_stop(gg[1]);
        CHECK(!netc_drop(gg[0], 0, NET_BYE_REPLACED));              /* a guest cannot drop */
        /* a restarted A (new context, new port) while its old link lives: the old one is dropped first */
        CHECK(dup_connect(gg[2], "ID A") == 2);
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_DISCONNECT && ev.peer == 1 && ev.code == NET_BYE_REPLACED);
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 2); net_free(ev.data);
        CHECK(!netc_peer_connected(d, 1) && netc_peer_connected(d, 2));
        /* full session (B, C, D): a restarted C still gets in, in its old slot's place */
        CHECK(dup_connect(gg[1], "ID B") == 1);
        CHECK(dup_connect(gg[3], "ID C") == 3);
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 1); net_free(ev.data);
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 3); net_free(ev.data);
        rlen = sizeof reply;
        CHECK(netc_connect(gg[4], "127.0.0.1", PORT + 1, "ID E", 4, 3000, reply, &rlen) == NET_FULL);   /* a new player: full */
        CHECK(dup_connect(gg[4], "ID C") == 3);
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_DISCONNECT && ev.peer == 3 && ev.code == NET_BYE_REPLACED);
        CHECK(wait_ev(d, &ev, 1000) && ev.type == NET_EV_CONNECT && ev.peer == 3); net_free(ev.data);
        CHECK(wait_ev(gg[3], &ev, 1000) && ev.type == NET_EV_CONNECT); net_free(ev.data);
        CHECK(wait_ev(gg[3], &ev, 2000) && ev.type == NET_EV_DISCONNECT && ev.peer == 0);
        CHECK(netc_peer_connected(d, 1) && netc_peer_connected(d, 2) && netc_peer_connected(d, 3));
        netc_stop(d);
        for (i = 0; i < 5; i++) netc_destroy(gg[i]);
        netc_destroy(d);
    }

    printf(fails ? "\n%d CHECK(S) FAILED\n" : "\nALL PASSED\n", fails);
    return fails ? 1 : 0;
}
