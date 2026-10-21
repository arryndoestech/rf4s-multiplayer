/* rf4mp_relay - a tiny UDP relay for the RF4S multiplayer mod (DESIGN.md section 4, Relay).
 *
 * For players whose routers defeat hole punching (symmetric NAT, carrier-grade NAT on both sides):
 * run this on any machine both players can reach (a VPS, or a PC with the port forwarded), and set
 * `relay=<that machine>:<port>` in [mp] of rf4mp.ini on the host and the guests. Nothing is hosted
 * by the mod's authors; whoever runs it sees only the game's datagrams (sizes, timing, addresses).
 *
 *   rf4mp_relay [port]          default port 47775 (UDP); prints one line per host / guest / expiry
 *
 * The host registers its session (the number in its join code) with R_HOST every 15 s; a guest
 * joining with that code sends R_JOIN and gets a channel. The relay then tells both sides each
 * other's public endpoint (so they try a direct, punched link first) and forwards R_DATA between
 * them: from a guest to its session's host tagged with the guest's channel, from the host to the
 * guest named by the channel. Entries expire after 60 s of silence. Formats: src/natproto.h.
 *
 * Build: Windows  relay\build_relay.bat  (build\rf4mp_relay.exe)
 *        Linux    cc -O2 -o rf4mp_relay relay/rf4mp_relay.c        (from the repository root)
 * RELAY_NO_MAIN builds it as a library for tests/nat_test.c (relay_serve on a thread).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
static long now_s(void) { return (long)(GetTickCount64() / 1000); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define closesocket close
static long now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long)t.tv_sec; }
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/natproto.h"

#define MAX_HOSTS  256
#define MAX_GUESTS 1024
#define EXPIRE_S   60
#define MAX_DGRAM  1400

typedef struct { int used; uint32_t session; struct sockaddr_in a; long last; } HostEnt;
typedef struct { int used; uint32_t session; uint16_t chan; struct sockaddr_in a; long last; } GuestEnt;

typedef struct {
    sock_t s;
    HostEnt host[MAX_HOSTS];
    GuestEnt guest[MAX_GUESTS];
    uint16_t nextChan;
    void (*log)(const char *fmt, ...);
} Relay;

static void rlog_default(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static int same(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static const char *astr(const struct sockaddr_in *a, char *buf, int cap)
{
    const uint8_t *ip = (const uint8_t *)&a->sin_addr.s_addr;
    snprintf(buf, cap, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], ntohs(a->sin_port));
    return buf;
}

static void reply(Relay *r, const struct sockaddr_in *to, int type, uint16_t chan, uint32_t session, const uint8_t *body, int n)
{
    uint8_t b[RLY_HDR + MAX_DGRAM];
    rly_put(b, type, chan, session);
    if (n > 0) memcpy(b + RLY_HDR, body, n);
    sendto(r->s, (const char *)b, RLY_HDR + n, 0, (const struct sockaddr *)to, (int)sizeof *to);
}

static HostEnt *find_host(Relay *r, uint32_t session)
{
    int i;
    for (i = 0; i < MAX_HOSTS; i++) if (r->host[i].used && r->host[i].session == session) return &r->host[i];
    return NULL;
}

static GuestEnt *find_guest_addr(Relay *r, const struct sockaddr_in *a)
{
    int i;
    for (i = 0; i < MAX_GUESTS; i++) if (r->guest[i].used && same(&r->guest[i].a, a)) return &r->guest[i];
    return NULL;
}

static GuestEnt *find_guest_chan(Relay *r, uint32_t session, uint16_t chan)
{
    int i;
    for (i = 0; i < MAX_GUESTS; i++)
        if (r->guest[i].used && r->guest[i].chan == chan && r->guest[i].session == session) return &r->guest[i];
    return NULL;
}

static uint16_t new_chan(Relay *r)
{
    int tries;
    for (tries = 0; tries < 65536; tries++) {
        int i, used = 0;
        uint16_t c = ++r->nextChan;
        if (!c) continue;                         /* 0 = "the host" on a guest */
        for (i = 0; i < MAX_GUESTS && !used; i++) used = r->guest[i].used && r->guest[i].chan == c;
        if (!used) return c;
    }
    return 0;
}

static void expire(Relay *r, long now)
{
    char as[32];
    int i;
    for (i = 0; i < MAX_HOSTS; i++)
        if (r->host[i].used && now - r->host[i].last > EXPIRE_S) {
            r->log("host %s (session %08X) expired", astr(&r->host[i].a, as, sizeof as), r->host[i].session);
            r->host[i].used = 0;
        }
    for (i = 0; i < MAX_GUESTS; i++)
        if (r->guest[i].used && now - r->guest[i].last > EXPIRE_S) {
            r->log("guest %s (session %08X, channel %u) expired", astr(&r->guest[i].a, as, sizeof as), r->guest[i].session, r->guest[i].chan);
            r->guest[i].used = 0;
        }
}

static void on_packet(Relay *r, const struct sockaddr_in *from, const uint8_t *b, int n, long now)
{
    char as[32];
    uint8_t ep[12];
    int type, i;
    uint16_t chan;
    uint32_t session;
    HostEnt *h;
    GuestEnt *g;
    if (!rly_get(b, n, &type, &chan, &session) || !session) return;
    switch (type) {
    case R_HOST:
        h = find_host(r, session);
        if (h && !same(&h->a, from)) {            /* held by another address until it expires */
            reply(r, from, R_ERR, RE_TAKEN, session, NULL, 0);
            return;
        }
        if (!h) {
            for (i = 0; i < MAX_HOSTS && r->host[i].used; i++) ;
            if (i == MAX_HOSTS) { reply(r, from, R_ERR, RE_FULL, session, NULL, 0); return; }
            h = &r->host[i];
            h->used = 1;
            h->session = session;
            h->a = *from;
            r->log("host %s registered session %08X", astr(from, as, sizeof as), session);
        }
        h->last = now;
        ep_put(ep, from->sin_addr.s_addr, ntohs(from->sin_port));
        reply(r, from, R_HOSTOK, 0, session, ep, 6);
        return;
    case R_JOIN:
        if (!(h = find_host(r, session))) { reply(r, from, R_ERR, RE_NOHOST, session, NULL, 0); return; }
        if ((g = find_guest_addr(r, from)) != NULL && g->session != session) g->used = 0;   /* joins another session now */
        if (!g || !g->used) {
            for (i = 0; i < MAX_GUESTS && r->guest[i].used; i++) ;
            if (i == MAX_GUESTS || !(chan = new_chan(r))) { reply(r, from, R_ERR, RE_FULL, session, NULL, 0); return; }
            g = &r->guest[i];
            g->used = 1;
            g->session = session;
            g->chan = chan;
            g->a = *from;
            r->log("guest %s joined session %08X (channel %u)", astr(from, as, sizeof as), session, chan);
        }
        g->last = now;
        ep_put(ep, h->a.sin_addr.s_addr, ntohs(h->a.sin_port));
        ep_put(ep + 6, from->sin_addr.s_addr, ntohs(from->sin_port));
        reply(r, from, R_JOINOK, g->chan, session, ep, 12);
        reply(r, &h->a, R_PEER, g->chan, session, ep + 6, 6);
        return;
    case R_DATA:
        if (n <= RLY_HDR || n - RLY_HDR > MAX_DGRAM) return;
        if ((h = find_host(r, session)) != NULL && same(&h->a, from)) {
            if (!(g = find_guest_chan(r, session, chan))) return;
            h->last = now;
            reply(r, &g->a, R_DATA, chan, session, b + RLY_HDR, n - RLY_HDR);
        } else if ((g = find_guest_addr(r, from)) != NULL && g->session == session) {
            if (!(h = find_host(r, session))) return;
            g->last = now;
            reply(r, &h->a, R_DATA, g->chan, session, b + RLY_HDR, n - RLY_HDR);
        }
        return;
    }
}

/* Serves UDP port until *stop turns non-zero (checked every second). log NULL = stdout.
 * Returns 0 when stopped, 1 when the port could not be opened. */
int relay_serve(unsigned short port, volatile long *stop, void (*log)(const char *fmt, ...))
{
    Relay *r = (Relay *)calloc(1, sizeof *r);
    struct sockaddr_in a;
    long last = now_s();
#ifdef _WIN32
    WSADATA w;
    DWORD off = FALSE, ret, tmo = 1000;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return 1;
#else
    struct timeval tmo;
    tmo.tv_sec = 1;
    tmo.tv_usec = 0;
#endif
    if (!r) return 1;
    r->log = log ? log : rlog_default;
    r->s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (r->s == BAD_SOCK || bind(r->s, (struct sockaddr *)&a, sizeof a)) {
        r->log("rf4mp_relay: cannot open UDP port %u", port);
        if (r->s != BAD_SOCK) closesocket(r->s);
        free(r);
        return 1;
    }
#ifdef _WIN32
    WSAIoctl(r->s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &ret, NULL, NULL);
#endif
    setsockopt(r->s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    r->log("rf4mp_relay: serving UDP %u", port);
    while (!stop || !*stop) {
        uint8_t b[RLY_HDR + MAX_DGRAM + 64];
        struct sockaddr_in from;
#ifdef _WIN32
        int fl = sizeof from;
#else
        socklen_t fl = sizeof from;
#endif
        int n = (int)recvfrom(r->s, (char *)b, sizeof b, 0, (struct sockaddr *)&from, &fl);
        long now = now_s();
        if (n > 0 && from.sin_family == AF_INET) on_packet(r, &from, b, n, now);
        if (now != last) { expire(r, now); last = now; }
    }
    closesocket(r->s);
    free(r);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}

#ifndef RELAY_NO_MAIN
int main(int argc, char **argv)
{
    long port = argc > 1 ? strtol(argv[1], NULL, 10) : NAT_RELAY_PORT;
    if (port <= 0 || port > 65535 || (argc > 1 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")))) {
        printf("usage: rf4mp_relay [udp_port]   (default %d)\n", NAT_RELAY_PORT);
        return 2;
    }
    return relay_serve((unsigned short)port, NULL, NULL);
}
#endif
