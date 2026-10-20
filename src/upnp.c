/* Automatic port forwarding for the host (see upnp.h).
 *
 * UPnP IGD: SSDP M-SEARCH from the default-route interface to 239.255.255.250:1900 for the IGD and
 * WAN*Connection targets; for each LOCATION, fetch the device description (plain HTTP/1.1 over TCP),
 * pick a WANIPConnection / WANPPPConnection service (the first whose GetExternalIPAddress returns an
 * address), AddPortMapping UDP port->port to the LAN address of the interface that reaches it, lease
 * 3600 s renewed every 1800 s (lease 0 if the router answers 725 OnlyPermanentLeasesSupported).
 * NAT-PMP (RFC 6886, UDP 5351 to the default gateway) is tried when UPnP gives no mapping.
 * XML handling is a case-insensitive element search that ignores namespace prefixes.
 *
 * Mapping ownership between the thread and upnp_stop (which may run in DllMain at process exit,
 * after the thread was killed) goes through s_map with interlocked compare-exchange:
 * NONE -> BUSY (request in flight) -> DONE (mapped); upnp_stop swaps in CLOSED and deletes if it
 * saw BUSY or DONE; a thread that finds CLOSED after its own request deletes as well. A duplicate
 * delete is harmless (714 NoSuchEntryInArray).
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "upnp.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

#define LEASE_S     3600u
#define CONNECT_MS  2000
#define HTTP_MS     4000
#define SSDP_MS     2500
#define STOP_WAIT   2500
#define DESC_MAX    (64 * 1024)
#define SOAP_MAX    (16 * 1024)
#define MAX_LOCS    8
#define UA          "Windows/10.0 UPnP/1.1 RF4S-MP/1.0"
#define MAP_DESC    "RF4S multiplayer"

enum { MAP_NONE, MAP_BUSY, MAP_DONE, MAP_CLOSED };
enum { KIND_NONE, KIND_UPNP, KIND_NATPMP };

typedef struct { char host[64]; uint16_t port; char path[256]; } Url;

typedef struct {
    Url  ctl;            /* control URL */
    char type[128];      /* service type, e.g. urn:schemas-upnp-org:service:WANIPConnection:1 */
    char gw[64];         /* host of the description URL (the router) */
    char lan[16];        /* our address on the interface that reaches the control URL */
    char ext[16];        /* GetExternalIPAddress result, "" if unknown */
} Igd;

static INIT_ONCE        s_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION s_cs;
static HANDLE           s_thread, s_stopEv;
static volatile LONG    s_stop, s_map;
static upnp_log_fn      s_log;
static uint16_t         s_port;

/* status, under s_cs */
static int      s_state;
static char     s_method[8], s_lan[16], s_gw[64], s_ext[16], s_why[200];
static uint16_t s_extPort;
static int      s_extPrivate;

/* the mapping in place; written by the thread before s_map leaves NONE */
static int      s_kind;
static Igd      s_igd;
static char     s_natGw[16];
static uint32_t s_lease;

/* test hooks (tests/upnp_probe.c includes this file): a description URL instead of SSDP, no
 * NAT-PMP, a short renewal period */
static const char *s_testLocation;
static int         s_testNoNatpmp;
static DWORD       s_testRenewMs;

static BOOL CALLBACK init_cs(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; InitializeCriticalSection(&s_cs); return TRUE; }
static void lock(void)   { InitOnceExecuteOnce(&s_once, init_cs, NULL, NULL); EnterCriticalSection(&s_cs); }
static void unlock(void) { LeaveCriticalSection(&s_cs); }

static void ulog(const char *fmt, ...)
{
    char b[600];
    va_list ap;
    if (!s_log) return;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    s_log("%s", b);
}

/* ------------------------------------------------------------------ strings */

static void scopy(char *d, size_t n, const char *s, size_t len)
{
    if (!n) return;
    if (len > n - 1) len = n - 1;
    memcpy(d, s, len);
    d[len] = 0;
}
#define SCOPY(d, s) scopy((d), sizeof(d), (s), strlen(s))

static const char *ci_find(const char *h, const char *e, const char *needle)
{
    size_t n = strlen(needle);
    for (; h + n <= e; h++) if (!_strnicmp(h, needle, n)) return h;
    return NULL;
}

static int is_private(const char *ip)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 1;
    return a == 0 || a == 10 || a == 127 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168)
        || (a == 100 && b >= 64 && b <= 127) || (a == 169 && b == 254) || a >= 224;
}

/* Header `name` in [h,e) (one header per line, any case); copies its trimmed value. */
static int hdr_value(const char *h, const char *e, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    while (h < e) {
        const char *nlp = (const char *)memchr(h, '\n', (size_t)(e - h)), *le = nlp ? nlp : e;
        if ((size_t)(le - h) > nl && !_strnicmp(h, name, nl) && h[nl] == ':') {
            const char *v = h + nl + 1, *ve = le;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && isspace((unsigned char)ve[-1])) ve--;
            scopy(out, n, v, (size_t)(ve - v));
            return 1;
        }
        h = le + 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ URLs */

static int url_parse(const char *u, Url *out)
{
    const char *h, *p, *c;
    memset(out, 0, sizeof *out);
    if (_strnicmp(u, "http://", 7)) return 0;
    h = u + 7;
    if (*h == '[') return 0;                              /* IPv6 literal: not supported */
    for (p = h; *p && *p != '/' && *p != '?'; p++) {}
    for (c = h; c < p && *c != ':'; c++) {}
    if (c == h || (size_t)(c - h) >= sizeof out->host) return 0;
    scopy(out->host, sizeof out->host, h, (size_t)(c - h));
    out->port = 80;
    if (c < p) {
        long v = strtol(c + 1, NULL, 10);
        if (v <= 0 || v > 65535) return 0;
        out->port = (uint16_t)v;
    }
    if (*p == '/') SCOPY(out->path, p);
    else { out->path[0] = '/'; scopy(out->path + 1, sizeof out->path - 1, p, strlen(p)); }
    return 1;
}

/* ref against base: absolute http URL, absolute path, or relative to base's directory. */
static int url_resolve(const Url *base, const char *ref, Url *out)
{
    const char *slash;
    size_t keep;
    if (!_strnicmp(ref, "http://", 7)) return url_parse(ref, out);
    *out = *base;
    if (ref[0] == '/') { SCOPY(out->path, ref); return 1; }
    slash = strrchr(base->path, '/');
    keep = slash ? (size_t)(slash - base->path) + 1 : 0;
    if (!keep) { out->path[0] = '/'; keep = 1; }
    if (keep + strlen(ref) >= sizeof out->path) return 0;
    strcpy(out->path + keep, ref);
    return 1;
}

/* ------------------------------------------------------------------ XML */

/* Skips a namespace prefix: [n,ne) "s:Body" -> "Body". */
static const char *xml_local(const char *n, const char *ne)
{
    const char *q, *r = n;
    for (q = n; q < ne; q++) if (*q == ':') r = q + 1;
    return r;
}

/* Next element `name` (any prefix, any case) in [p,e). Returns its content start, *cend = content
 * end (the closing tag), *after = past the closing tag; NULL if none. Same-name nesting is not
 * handled (not needed: service, serviceType, controlURL, URLBase and the SOAP fields never nest). */
static const char *xml_elem(const char *p, const char *e, const char *name, const char **cend, const char **after)
{
    size_t nl = strlen(name);
    while (p < e) {
        const char *t = (const char *)memchr(p, '<', (size_t)(e - p)), *n, *ne, *gt, *ln;
        if (!t || t + 1 >= e) return NULL;
        n = t + 1;
        if (*n == '/' || *n == '?' || *n == '!') { p = n; continue; }
        for (ne = n; ne < e && !isspace((unsigned char)*ne) && *ne != '>' && *ne != '/'; ne++) {}
        gt = (const char *)memchr(ne, '>', (size_t)(e - ne));
        if (!gt) return NULL;
        ln = xml_local(n, ne);
        if ((size_t)(ne - ln) == nl && !_strnicmp(ln, name, nl)) {
            const char *cs = gt + 1, *q = cs;
            if (gt[-1] == '/') { *cend = cs; *after = cs; return cs; }     /* <x/> */
            while (q < e) {
                const char *lt = (const char *)memchr(q, '<', (size_t)(e - q)), *m, *me, *cl;
                if (!lt) return NULL;
                if (lt + 1 < e && lt[1] == '/') {
                    m = lt + 2;
                    for (me = m; me < e && *me != '>' && !isspace((unsigned char)*me); me++) {}
                    cl = xml_local(m, me);
                    if ((size_t)(me - cl) == nl && !_strnicmp(cl, name, nl)) {
                        const char *g2 = (const char *)memchr(me, '>', (size_t)(e - me));
                        *cend = lt;
                        *after = g2 ? g2 + 1 : e;
                        return cs;
                    }
                }
                q = lt + 1;
            }
            return NULL;
        }
        p = gt + 1;
    }
    return NULL;
}

static void xml_unescape(char *d, size_t n, const char *s, const char *e)
{
    static const struct { const char *ent; char c; } t[] = {
        { "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
    size_t o = 0;
    while (s < e && o + 1 < n) {
        int k, hit = 0;
        if (*s == '&')
            for (k = 0; k < 5; k++) {
                size_t l = strlen(t[k].ent);
                if ((size_t)(e - s) >= l && !memcmp(s, t[k].ent, l)) { d[o++] = t[k].c; s += l; hit = 1; break; }
            }
        if (!hit) d[o++] = *s++;
    }
    d[o] = 0;
}

/* Text of the first element `name` in [p,e), trimmed and unescaped. */
static int xml_text(const char *p, const char *e, const char *name, char *out, size_t n)
{
    const char *ce, *after, *cs = xml_elem(p, e, name, &ce, &after);
    if (!cs) { if (n) out[0] = 0; return 0; }
    while (cs < ce && isspace((unsigned char)*cs)) cs++;
    while (ce > cs && isspace((unsigned char)ce[-1])) ce--;
    xml_unescape(out, n, cs, ce);
    return 1;
}

/* ------------------------------------------------------------------ sockets */

static int resolve4(const char *host, struct in_addr *out)
{
    struct addrinfo hints, *res = NULL;
    if (inet_pton(AF_INET, host, out) == 1) return 1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    if (getaddrinfo(host, NULL, &hints, &res) || !res) return 0;
    *out = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 1;
}

/* Our address on the interface that routes to host (a UDP connect only looks up the route). */
static int local_ip_toward(const char *host, char out[16])
{
    struct sockaddr_in a, me;
    int len = sizeof me, ok = 0;
    SOCKET s;
    out[0] = 0;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(1900);
    if (!resolve4(host, &a.sin_addr)) return 0;
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    if (!connect(s, (struct sockaddr *)&a, sizeof a) && !getsockname(s, (struct sockaddr *)&me, &len)
        && me.sin_addr.s_addr != 0)
        ok = inet_ntop(AF_INET, &me.sin_addr, out, 16) != NULL;
    closesocket(s);
    return ok;
}

static int default_gateway(char out[16])
{
    MIB_IPFORWARDROW row;
    struct in_addr dst, gw;
    out[0] = 0;
    inet_pton(AF_INET, "8.8.8.8", &dst);
    if (GetBestRoute(dst.s_addr, 0, &row) != NO_ERROR || !row.dwForwardNextHop) return 0;
    gw.s_addr = row.dwForwardNextHop;
    return inet_ntop(AF_INET, &gw, out, 16) != NULL;
}

static SOCKET tcp_open(const char *host, uint16_t port, int ms)
{
    struct sockaddr_in a;
    struct timeval tv;
    fd_set wf, ef;
    u_long nb = 1;
    DWORD to = HTTP_MS;
    SOCKET s;
    int r;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (!resolve4(host, &a.sin_addr)) return INVALID_SOCKET;
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    ioctlsocket(s, FIONBIO, &nb);
    r = connect(s, (struct sockaddr *)&a, sizeof a);
    if (r == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) goto fail;
        FD_ZERO(&wf); FD_ZERO(&ef);
        FD_SET(s, &wf); FD_SET(s, &ef);
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        if (select(0, NULL, &wf, &ef, &tv) <= 0 || FD_ISSET(s, &ef) || !FD_ISSET(s, &wf)) goto fail;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof to);
    return s;
fail:
    closesocket(s);
    return INVALID_SOCKET;
}

/* ------------------------------------------------------------------ HTTP */

static int dechunk(char *b, int n)
{
    char *r = b, *e = b + n, *w = b;
    while (r < e) {
        char *end, *nl;
        unsigned long sz = strtoul(r, &end, 16);
        if (end == r) break;
        nl = (char *)memchr(end, '\n', (size_t)(e - end));
        if (!nl) break;
        r = nl + 1;
        if (!sz) break;
        if (sz > (unsigned long)(e - r)) sz = (unsigned long)(e - r);
        memmove(w, r, sz);
        w += sz;
        r += sz;
        if (r < e && *r == '\r') r++;
        if (r < e && *r == '\n') r++;
    }
    return (int)(w - b);
}

/* Is the response in buf complete (so a server that ignores Connection: close costs no timeout)? */
static int http_complete(const char *buf, int got)
{
    const char *he = strstr(buf, "\r\n\r\n");
    char v[32];
    if (!he) return 0;
    if (hdr_value(buf, he, "Content-Length", v, sizeof v)) return got >= (int)(he + 4 - buf) + atoi(v);
    if (hdr_value(buf, he, "Transfer-Encoding", v, sizeof v) && !_stricmp(v, "chunked"))
        return got >= 5 && !memcmp(buf + got - 5, "0\r\n\r\n", 5);
    return 0;
}

/* Status code, body moved to buf (de-chunked, NUL-terminated); -1 if not an HTTP response. */
static int http_parse(char *buf, int got)
{
    char *he = strstr(buf, "\r\n\r\n"), *sp, v[32];
    int st, hl, n, chunked;
    if (strncmp(buf, "HTTP/1.", 7) || !he || !(sp = strchr(buf, ' '))) return -1;
    st = atoi(sp + 1);
    chunked = hdr_value(buf, he, "Transfer-Encoding", v, sizeof v) && !_stricmp(v, "chunked");
    hl = (int)(he + 4 - buf);
    n = got - hl;
    memmove(buf, buf + hl, (size_t)n);
    buf[n] = 0;
    if (chunked) { n = dechunk(buf, n); buf[n] = 0; }
    return st;
}

/* One HTTP/1.1 request; returns the status with the body in buf, or -1 (no answer). */
static int http(const Url *u, const char *method, const char *hdrs, const char *body, char *buf, int cap)
{
    int bl = body ? (int)strlen(body) : 0, hl, got = 0, sent = 0, r;
    char *req = (char *)malloc((size_t)bl + 1024);
    ULONGLONG deadline;
    SOCKET s;
    buf[0] = 0;
    if (!req) return -1;
    hl = snprintf(req, 1024, "%s %s HTTP/1.1\r\nHost: %s:%u\r\nUser-Agent: " UA "\r\nConnection: close\r\n%s",
                  method, u->path, u->host, (unsigned)u->port, hdrs ? hdrs : "");
    if (hl < 0 || hl > 960) { free(req); return -1; }
    if (body) hl += snprintf(req + hl, (size_t)(1024 - hl), "Content-Length: %d\r\n", bl);
    hl += snprintf(req + hl, (size_t)(1024 - hl), "\r\n");
    if (bl) memcpy(req + hl, body, (size_t)bl);
    hl += bl;
    s = tcp_open(u->host, u->port, CONNECT_MS);
    if (s == INVALID_SOCKET) { free(req); return -1; }
    while (sent < hl && (r = send(s, req + sent, hl - sent, 0)) > 0) sent += r;
    free(req);
    if (sent < hl) { closesocket(s); return -1; }
    deadline = GetTickCount64() + HTTP_MS;
    while (got < cap - 1 && GetTickCount64() < deadline) {
        r = recv(s, buf + got, cap - 1 - got, 0);
        if (r <= 0) break;
        got += r;
        buf[got] = 0;
        if (http_complete(buf, got)) break;
    }
    closesocket(s);
    buf[got] = 0;
    return http_parse(buf, got);
}

/* ------------------------------------------------------------------ SSDP */

static const char *const s_targets[] = {
    "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
    "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANIPConnection:2",
    "urn:schemas-upnp-org:service:WANPPPConnection:1",
};

/* LOCATION of an M-SEARCH answer ("HTTP/1.1 200 OK"); 0 for anything else. */
static int ssdp_location(const char *resp, int n, char *out, size_t outn)
{
    const char *e = resp + n;
    if (n < 12 || _strnicmp(resp, "HTTP/1.", 7) || !ci_find(resp, resp + 16 < e ? resp + 16 : e, " 200")) return 0;
    return hdr_value(resp, e, "LOCATION", out, outn) && !_strnicmp(out, "http://", 7);
}

static int ssdp_discover(const char *lan, char locs[][256], int max)
{
    struct sockaddr_in me, mc, from;
    char buf[1537], loc[256], fromIp[16];
    int n = 0, i, k, ttl = 2, fl;
    ULONGLONG t0 = GetTickCount64(), first = 0, now;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    if (lan[0]) inet_pton(AF_INET, lan, &me.sin_addr);
    if (bind(s, (struct sockaddr *)&me, sizeof me)) { me.sin_addr.s_addr = 0; bind(s, (struct sockaddr *)&me, sizeof me); }
    if (me.sin_addr.s_addr) setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&me.sin_addr, sizeof me.sin_addr);
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (const char *)&ttl, sizeof ttl);
    memset(&mc, 0, sizeof mc);
    mc.sin_family = AF_INET;
    mc.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &mc.sin_addr);
    for (k = 0; ; ) {
        now = GetTickCount64();
        if (s_stop || now - t0 >= SSDP_MS || (first && now - first >= 600)) break;
        if (k < 2 && now - t0 >= (ULONGLONG)k * 800) {      /* two rounds, 800 ms apart */
            for (i = 0; i < (int)(sizeof s_targets / sizeof *s_targets); i++) {
                char req[300];
                int rl = snprintf(req, sizeof req, "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                                  "MAN: \"ssdp:discover\"\r\nMX: 2\r\nST: %s\r\n\r\n", s_targets[i]);
                sendto(s, req, rl, 0, (struct sockaddr *)&mc, sizeof mc);
            }
            k++;
        }
        {
            fd_set rf;
            struct timeval tv = { 0, 100000 };
            FD_ZERO(&rf);
            FD_SET(s, &rf);
            if (select(0, &rf, NULL, NULL, &tv) <= 0) continue;
        }
        fl = sizeof from;
        i = recvfrom(s, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
        if (i <= 0) continue;
        buf[i] = 0;
        if (!ssdp_location(buf, i, loc, sizeof loc)) continue;
        for (i = 0; i < n && strcmp(locs[i], loc); i++) {}
        if (i < n || n >= max) continue;
        SCOPY(locs[n], loc);
        n++;
        if (!first) first = GetTickCount64();
        inet_ntop(AF_INET, &from.sin_addr, fromIp, sizeof fromIp);
        ulog("UPnP: %s answered, description %s", fromIp, loc);
    }
    closesocket(s);
    return n;
}

/* ------------------------------------------------------------------ IGD control (SOAP) */

/* 1 = 200 OK (response body in resp), 0 = UPnP fault (*code / desc), -1 = no answer. */
static int soap(const Igd *g, const char *action, const char *args, char *resp, int cap, int *code, char *desc, size_t dn)
{
    char hdr[300], tmp[16];
    size_t bl = strlen(args) + 2 * strlen(action) + strlen(g->type) + 400;
    char *body = (char *)malloc(bl);
    int st;
    *code = 0;
    desc[0] = 0;
    if (!body) return -1;
    snprintf(body, bl, "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s>"
             "</s:Body></s:Envelope>\r\n", action, g->type, args, action);
    snprintf(hdr, sizeof hdr, "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"%s#%s\"\r\n", g->type, action);
    st = http(&g->ctl, "POST", hdr, body, resp, cap);
    free(body);
    if (st == 200) return 1;
    if (st < 0) { scopy(desc, dn, "no answer", 9); return -1; }
    if (xml_text(resp, resp + strlen(resp), "errorCode", tmp, sizeof tmp)) *code = atoi(tmp);
    xml_text(resp, resp + strlen(resp), "errorDescription", desc, dn);
    if (!*code) { *code = st; if (!desc[0]) snprintf(desc, dn, "HTTP %d", st); }
    return 0;
}

static void fault_reason(char *why, size_t n, const char *what, int code, const char *desc)
{
    const char *hint = code == 606 ? " - the router does not let programs change port forwarding; enable UPnP in its settings"
                     : code == 718 ? " - the port is already forwarded to another device"
                     : code == 728 ? " - the router's forwarding table is full"
                     : code == 729 ? " - the router reserves this port for something else" : "";
    snprintf(why, n, "%s: error %d%s%s%s", what, code, desc[0] ? " " : "", desc, hint);
}

static int igd_ext_ip(const Igd *g, char out[16])
{
    char *resp = (char *)malloc(SOAP_MAX), desc[96], ip[64];
    int code, r;
    out[0] = 0;
    if (!resp) return -1;
    r = soap(g, "GetExternalIPAddress", "", resp, SOAP_MAX, &code, desc, sizeof desc);
    if (r == 1 && xml_text(resp, resp + strlen(resp), "NewExternalIPAddress", ip, sizeof ip)) {
        struct in_addr a;
        if (inet_pton(AF_INET, ip, &a) == 1 && a.s_addr) scopy(out, 16, ip, strlen(ip));
    }
    free(resp);
    return r;
}

/* GetSpecificPortMappingEntry: 1 found (internal client in who), 0 fault (*code; 714 = none), -1. */
static int igd_get_entry(const Igd *g, uint16_t port, char *who, size_t wn, int *code)
{
    char args[200], *resp = (char *)malloc(SOAP_MAX), desc[96];
    int r;
    who[0] = 0;
    if (!resp) return -1;
    snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>", (unsigned)port);
    r = soap(g, "GetSpecificPortMappingEntry", args, resp, SOAP_MAX, code, desc, sizeof desc);
    if (r == 1) xml_text(resp, resp + strlen(resp), "NewInternalClient", who, wn);
    free(resp);
    return r;
}

/* 1 = mapped (*lease = the lease in force), 0 = refused (why), -1 = no answer (why). */
static int igd_map(const Igd *g, uint16_t port, uint32_t *lease, char *why, size_t wn)
{
    char args[700], *resp = (char *)malloc(SOAP_MAX), desc[96], who[64];
    int r, code, ec;
    if (!resp) { scopy(why, wn, "out of memory", 13); return -1; }
    for (;;) {
        snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort>"
                 "<NewProtocol>UDP</NewProtocol><NewInternalPort>%u</NewInternalPort><NewInternalClient>%s</NewInternalClient>"
                 "<NewEnabled>1</NewEnabled><NewPortMappingDescription>" MAP_DESC "</NewPortMappingDescription>"
                 "<NewLeaseDuration>%u</NewLeaseDuration>", (unsigned)port, (unsigned)port, g->lan, (unsigned)*lease);
        r = soap(g, "AddPortMapping", args, resp, SOAP_MAX, &code, desc, sizeof desc);
        if (r == 0 && code == 725 && *lease) { *lease = 0; continue; }   /* OnlyPermanentLeasesSupported */
        break;
    }
    free(resp);
    if (r == 1) return 1;
    if (r < 0) { snprintf(why, wn, "UPnP AddPortMapping: the router did not answer"); return -1; }
    if (code == 718) {   /* ConflictInMappingEntry: fine if the existing entry already points at us */
        if (igd_get_entry(g, port, who, sizeof who, &ec) == 1 && !strcmp(who, g->lan)) return 1;
        if (who[0]) { snprintf(why, wn, "UPnP: UDP %u is already forwarded to %s (another device)", (unsigned)port, who); return 0; }
    }
    fault_reason(why, wn, "UPnP AddPortMapping", code, desc);
    return 0;
}

static int igd_unmap(const Igd *g, uint16_t port)
{
    char args[200], *resp = (char *)malloc(SOAP_MAX), desc[96];
    int r, code;
    if (!resp) return -1;
    snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>", (unsigned)port);
    r = soap(g, "DeletePortMapping", args, resp, SOAP_MAX, &code, desc, sizeof desc);
    free(resp);
    return r == 1 || (r == 0 && code == 714) ? 1 : r;   /* 714 NoSuchEntryInArray: already gone */
}

/* Reads a description and picks its WAN connection service: the first whose GetExternalIPAddress
 * returns an address, else the first that answered at all. */
static int igd_probe(const char *location, Igd *out, char *why, size_t wn)
{
    char *buf = (char *)malloc(DESC_MAX), tmp[256];
    const char *p, *e, *cs, *ce, *after;
    Url du, base;
    Igd c, fallback = { 0 };
    int st, haveFallback = 0, services = 0;
    if (!buf) { scopy(why, wn, "out of memory", 13); return 0; }
    if (!url_parse(location, &du)) { snprintf(why, wn, "unusable description URL"); free(buf); return 0; }
    st = http(&du, "GET", NULL, NULL, buf, DESC_MAX);
    if (st != 200) { snprintf(why, wn, st < 0 ? "description: no answer" : "description: HTTP %d", st); free(buf); return 0; }
    e = buf + strlen(buf);
    base = du;
    if (xml_text(buf, e, "URLBase", tmp, sizeof tmp) && tmp[0]) { Url b; if (url_parse(tmp, &b)) base = b; }
    for (p = buf; (cs = xml_elem(p, e, "service", &ce, &after)) != NULL; p = after) {
        char type[128], ctl[256];
        int r;
        if (!xml_text(cs, ce, "serviceType", type, sizeof type) || !xml_text(cs, ce, "controlURL", ctl, sizeof ctl)) continue;
        if (!ci_find(type, type + strlen(type), "WANIPConnection:") && !ci_find(type, type + strlen(type), "WANPPPConnection:")) continue;
        services++;
        memset(&c, 0, sizeof c);
        SCOPY(c.type, type);
        SCOPY(c.gw, du.host);
        if (!url_resolve(&base, ctl, &c.ctl)) continue;
        if (!local_ip_toward(c.ctl.host, c.lan)) continue;
        r = igd_ext_ip(&c, c.ext);
        if (r == 1 && c.ext[0]) { *out = c; free(buf); return 1; }
        if (!haveFallback && r >= 0) { fallback = c; haveFallback = 1; }
    }
    free(buf);
    if (haveFallback) { *out = fallback; return 1; }
    snprintf(why, wn, services ? "the WAN connection service did not answer" : "not an internet gateway (no WANIPConnection/WANPPPConnection)");
    return 0;
}

/* ------------------------------------------------------------------ NAT-PMP (RFC 6886) */

/* 1 = answer (*result = its result code), 0 = no answer. abortable: give up when stopping. */
static int natpmp_call(const char *gw, const uint8_t *req, int rl, uint8_t *resp, int need, int op, int *result, int abortable)
{
    struct sockaddr_in a;
    int wait = 250, k, n;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return 0;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(5351);
    inet_pton(AF_INET, gw, &a.sin_addr);
    if (connect(s, (struct sockaddr *)&a, sizeof a)) { closesocket(s); return 0; }
    for (k = 0; k < 4 && !(abortable && s_stop); k++, wait *= 2) {
        ULONGLONG until = GetTickCount64() + (ULONGLONG)wait;
        send(s, (const char *)req, rl, 0);
        while (GetTickCount64() < until && !(abortable && s_stop)) {
            fd_set rf;
            struct timeval tv = { 0, 50000 };
            FD_ZERO(&rf);
            FD_SET(s, &rf);
            if (select(0, &rf, NULL, NULL, &tv) <= 0) continue;
            n = recv(s, (char *)resp, 16, 0);
            if (n < 0) { closesocket(s); return 0; }       /* ICMP port unreachable: no NAT-PMP */
            if (n >= need && resp[0] == 0 && resp[1] == op) {
                *result = resp[2] << 8 | resp[3];
                closesocket(s);
                return 1;
            }
        }
    }
    closesocket(s);
    return 0;
}

static const char *natpmp_reason(int res)
{
    return res == 1 ? "unsupported version" : res == 2 ? "refused (NAT-PMP is switched off in the router)"
         : res == 3 ? "the router has no internet connection" : res == 4 ? "the router is out of mappings"
         : res == 5 ? "unsupported request" : "unknown error";
}

/* life 0 = delete. Returns 1 mapped/deleted, 0 refused (*res), -1 no answer. */
static int natpmp_map(const char *gw, uint16_t port, uint32_t life, uint16_t *ext, uint32_t *got, int *res, int abortable)
{
    uint8_t req[12], resp[16];
    uint16_t want = life ? port : 0;
    req[0] = 0; req[1] = 1; req[2] = 0; req[3] = 0;                     /* version 0, map UDP */
    req[4] = (uint8_t)(port >> 8); req[5] = (uint8_t)port;
    req[6] = (uint8_t)(want >> 8); req[7] = (uint8_t)want;
    req[8] = (uint8_t)(life >> 24); req[9] = (uint8_t)(life >> 16); req[10] = (uint8_t)(life >> 8); req[11] = (uint8_t)life;
    *res = 0;
    if (!natpmp_call(gw, req, 12, resp, 16, 129, res, abortable)) return -1;
    if (*res) return 0;
    if (ext) *ext = (uint16_t)(resp[10] << 8 | resp[11]);
    if (got) *got = (uint32_t)resp[12] << 24 | (uint32_t)resp[13] << 16 | (uint32_t)resp[14] << 8 | resp[15];
    return 1;
}

/* ------------------------------------------------------------------ the thread */

static void unmap_current(void)
{
    int res;
    if (s_kind == KIND_UPNP) {
        int r = igd_unmap(&s_igd, s_port);
        ulog(r == 1 ? "UPnP: removed the UDP %u forwarding" : "UPnP: could not remove the UDP %u forwarding (it expires with its lease)", (unsigned)s_port);
    } else if (s_kind == KIND_NATPMP) {
        int r = natpmp_map(s_natGw, s_port, 0, NULL, NULL, &res, 0);
        ulog(r == 1 ? "NAT-PMP: removed the UDP %u forwarding" : "NAT-PMP: could not remove the UDP %u forwarding (it expires with its lease)", (unsigned)s_port);
    }
}

static void set_mapped(const char *method, const char *ext, uint16_t extPort)
{
    lock();
    s_state = UPNP_MAPPED;
    SCOPY(s_method, method);
    SCOPY(s_ext, ext);
    s_extPort = extPort;
    s_extPrivate = ext[0] && is_private(ext);
    s_why[0] = 0;
    unlock();
}

/* 1 mapped, 0 no gateway, -1 a gateway refused (why). */
static int try_upnp(char *why, size_t wn)
{
    char (*locs)[256] = (char (*)[256])malloc(MAX_LOCS * 256), lan[16], w[200], who[64];
    int n, i, found = 0, r, code;
    uint32_t lease = LEASE_S;
    Igd g;
    if (!locs) return 0;
    lock(); SCOPY(lan, s_lan); unlock();
    if (s_testLocation) { SCOPY(locs[0], s_testLocation); n = 1; }
    else n = ssdp_discover(lan, locs, MAX_LOCS);
    if (!n) ulog("UPnP: no router answered the search");
    for (i = 0; i < n && !found && !s_stop; i++) {
        if (igd_probe(locs[i], &g, w, sizeof w)) found = 1;
        else ulog("UPnP: %s: %s", locs[i], w);
    }
    free(locs);
    if (!found || s_stop) return 0;
    ulog("UPnP: gateway %s, %s at %s:%u%s, this PC %s, external address %s", g.gw, g.type, g.ctl.host,
         (unsigned)g.ctl.port, g.ctl.path, g.lan, g.ext[0] ? g.ext : "(not reported)");
    lock(); SCOPY(s_lan, g.lan); SCOPY(s_gw, g.gw); unlock();
    if (InterlockedCompareExchange(&s_map, MAP_BUSY, MAP_NONE) != MAP_NONE) return 0;
    s_igd = g;
    s_kind = KIND_UPNP;
    r = igd_map(&g, s_port, &lease, why, wn);
    if (r != 1) { InterlockedCompareExchange(&s_map, MAP_NONE, MAP_BUSY); return -1; }
    s_lease = lease;
    if (InterlockedCompareExchange(&s_map, MAP_DONE, MAP_BUSY) != MAP_BUSY) { igd_unmap(&g, s_port); return 0; }
    if (igd_get_entry(&g, s_port, who, sizeof who, &code) == 1)
        ulog("UPnP: router confirms UDP %u -> %s (lease %u s)", (unsigned)s_port, who[0] ? who : "?", (unsigned)lease);
    set_mapped("UPnP", g.ext, s_port);
    return 1;
}

static int try_natpmp(char *why, size_t wn)
{
    char gw[16], lan[16], ext[16] = "";
    uint8_t req[2] = { 0, 0 }, resp[16];
    int res, r;
    uint16_t ep = 0;
    uint32_t life = 0;
    if (!default_gateway(gw)) { ulog("NAT-PMP: no default gateway"); return 0; }
    if (!natpmp_call(gw, req, 2, resp, 12, 128, &res, 1)) { ulog("NAT-PMP: gateway %s did not answer", gw); return 0; }
    if (res) { snprintf(why, wn, "NAT-PMP: %s", natpmp_reason(res)); return -1; }
    inet_ntop(AF_INET, resp + 8, ext, sizeof ext);
    if (!strcmp(ext, "0.0.0.0")) ext[0] = 0;
    if (local_ip_toward(gw, lan)) { lock(); SCOPY(s_lan, lan); SCOPY(s_gw, gw); unlock(); }
    if (InterlockedCompareExchange(&s_map, MAP_BUSY, MAP_NONE) != MAP_NONE) return 0;
    SCOPY(s_natGw, gw);
    s_kind = KIND_NATPMP;
    r = natpmp_map(gw, s_port, LEASE_S, &ep, &life, &res, 1);
    if (r != 1) {
        InterlockedCompareExchange(&s_map, MAP_NONE, MAP_BUSY);
        snprintf(why, wn, r < 0 ? "NAT-PMP: the gateway stopped answering" : "NAT-PMP: %s", natpmp_reason(res));
        return -1;
    }
    s_lease = life;
    if (InterlockedCompareExchange(&s_map, MAP_DONE, MAP_BUSY) != MAP_BUSY) { natpmp_map(gw, s_port, 0, NULL, NULL, &res, 0); return 0; }
    ulog("NAT-PMP: gateway %s maps UDP %u -> %s:%u for %u s, external address %s", gw, (unsigned)ep, lan, (unsigned)s_port,
         (unsigned)life, ext[0] ? ext : "(not reported)");
    set_mapped("NAT-PMP", ext, ep);
    return 1;
}

static void log_summary(void)
{
    char b[320];
    upnp_status(b, sizeof b);
    ulog("%s", b);
    upnp_join_address(b, sizeof b);
    ulog("%s", b);
    if (upnp_hint(b, sizeof b)) ulog("%s", b);
}

/* Renews the mapping in place; 1 = ok. */
static int renew(void)
{
    char why[200], ext[16] = "";
    int res, r;
    uint16_t ep = 0;
    uint32_t life = s_lease;
    if (s_kind == KIND_UPNP) {
        r = igd_map(&s_igd, s_port, &life, why, sizeof why);
        if (r == 1) { igd_ext_ip(&s_igd, ext); if (!ext[0]) { lock(); SCOPY(ext, s_ext); unlock(); } ep = s_port; }
        else ulog("UPnP: renewal failed: %s", why);
    } else {
        r = natpmp_map(s_natGw, s_port, LEASE_S, &ep, &life, &res, 1);
        if (r == 1) { lock(); SCOPY(ext, s_ext); unlock(); }
        else ulog("NAT-PMP: renewal failed: %s", r < 0 ? "no answer" : natpmp_reason(res));
    }
    if (r != 1) return 0;
    s_lease = life;
    lock();
    if (strcmp(ext, s_ext) || ep != s_extPort) {
        unlock();
        set_mapped(s_method, ext, ep);
        log_summary();
        return 1;
    }
    unlock();
    return 1;
}

static DWORD WINAPI worker(LPVOID arg)
{
    char why[200] = "", why2[200] = "";
    int r, n = 0, retry = 0;
    (void)arg;
    r = try_upnp(why, sizeof why);
    if (r != 1 && !s_stop && !s_testNoNatpmp) n = try_natpmp(why2, sizeof why2);
    if (r != 1 && n != 1) {
        if (s_stop) return 0;
        lock();
        if (r < 0)      { s_state = UPNP_FAILED; SCOPY(s_why, why); }
        else if (n < 0) { s_state = UPNP_FAILED; SCOPY(s_why, why2); }
        else            { s_state = UPNP_UNAVAILABLE; SCOPY(s_why, "no UPnP or NAT-PMP router answered"); }
        unlock();
        log_summary();
        return 0;
    }
    log_summary();
    for (;;) {
        DWORD waitMs = s_testRenewMs ? s_testRenewMs : retry ? 60000 : s_lease ? s_lease * 500 : INFINITE;
        int ok;
        if (WaitForSingleObject(s_stopEv, waitMs) != WAIT_TIMEOUT) break;
        if (InterlockedCompareExchange(&s_map, MAP_BUSY, MAP_DONE) != MAP_DONE) break;
        ok = renew();
        if (InterlockedCompareExchange(&s_map, MAP_DONE, MAP_BUSY) != MAP_BUSY) { unmap_current(); break; }
        retry = !ok;
    }
    return 0;
}

/* ------------------------------------------------------------------ API */

int upnp_start(uint16_t port, int enabled, upnp_log_fn log)
{
    WSADATA w;
    char lan[16] = "";
    if (s_thread) return 1;
    s_log = log;
    s_port = port;
    if (WSAStartup(MAKEWORD(2, 2), &w)) {
        lock(); s_state = UPNP_FAILED; SCOPY(s_why, "Winsock did not start"); unlock();
        return 0;
    }
    local_ip_toward("8.8.8.8", lan);   /* route lookup only, no traffic */
    lock();
    s_state = enabled ? UPNP_WORKING : UPNP_OFF;
    SCOPY(s_lan, lan);
    s_gw[0] = s_ext[0] = s_method[0] = 0;
    s_extPort = port;
    s_extPrivate = 0;
    SCOPY(s_why, enabled ? "" : "off (upnp=0 in rf4mp.ini)");
    unlock();
    if (!enabled) { WSACleanup(); log_summary(); return 0; }
    s_stop = 0;
    s_map = MAP_NONE;
    s_kind = KIND_NONE;
    s_stopEv = CreateEventA(NULL, TRUE, FALSE, NULL);
    s_thread = s_stopEv ? CreateThread(NULL, 0, worker, NULL, 0, NULL) : NULL;
    if (!s_thread) {
        if (s_stopEv) CloseHandle(s_stopEv);
        s_stopEv = NULL;
        WSACleanup();
        lock(); s_state = UPNP_FAILED; SCOPY(s_why, "could not start its thread"); unlock();
        return 0;
    }
    ulog("port forwarding: asking the router for UDP %u (UPnP, then NAT-PMP)", (unsigned)port);
    return 1;
}

void upnp_stop(void)
{
    LONG prev;
    int alive;
    if (!s_thread) return;
    InterlockedExchange(&s_stop, 1);
    SetEvent(s_stopEv);
    alive = WaitForSingleObject(s_thread, STOP_WAIT) == WAIT_TIMEOUT;
    prev = InterlockedExchange(&s_map, MAP_CLOSED);
    if (prev == MAP_BUSY || prev == MAP_DONE) unmap_current();
    /* the status lock may be orphaned if the thread was killed at process exit: only try it */
    if (TryEnterCriticalSection(&s_cs)) { s_state = UPNP_OFF; SCOPY(s_why, "stopped"); s_ext[0] = 0; unlock(); }
    if (!alive) {
        CloseHandle(s_thread);
        CloseHandle(s_stopEv);
        s_thread = s_stopEv = NULL;
        WSACleanup();
    }
}

int upnp_state(void)
{
    int st;
    lock(); st = s_state; unlock();
    return st;
}

int upnp_status(char *buf, int n)
{
    int st;
    lock();
    st = s_state;
    switch (st) {
    case UPNP_WORKING:     snprintf(buf, (size_t)n, "Port forwarding: asking the router (UPnP / NAT-PMP)..."); break;
    case UPNP_MAPPED:      snprintf(buf, (size_t)n, "Port forwarding: %s, router %s forwards UDP %u to this PC (%s)",
                                    s_method, s_gw[0] ? s_gw : "?", (unsigned)s_extPort, s_lan); break;
    case UPNP_UNAVAILABLE: snprintf(buf, (size_t)n, "Port forwarding: not available - %s", s_why); break;
    case UPNP_FAILED:      snprintf(buf, (size_t)n, "Port forwarding: failed - %s", s_why); break;
    default:               snprintf(buf, (size_t)n, "Port forwarding: %s", s_why[0] ? s_why : "not started"); break;
    }
    unlock();
    return st;
}

int upnp_join_address(char *buf, int n)
{
    int r = 0;
    const char *lan;
    lock();
    lan = s_lan[0] ? s_lan : "<this PC's IP>";
    if (s_state == UPNP_MAPPED && s_ext[0] && !s_extPrivate) {
        snprintf(buf, (size_t)n, "Join address: %s:%u  (same network: %s:%u)", s_ext, (unsigned)s_extPort, lan, (unsigned)s_port);
        r = 1;
    } else if (s_state == UPNP_MAPPED && !s_ext[0]) {
        snprintf(buf, (size_t)n, "Join address: <your public IP>:%u  (same network: %s:%u)", (unsigned)s_extPort, lan, (unsigned)s_port);
        r = 1;
    } else
        snprintf(buf, (size_t)n, "Join address: %s:%u  (this network only)", lan, (unsigned)s_port);
    unlock();
    return r;
}

int upnp_hint(char *buf, int n)
{
    int r = 1;
    const char *lan;
    lock();
    lan = s_lan[0] ? s_lan : "this PC";
    if (s_state == UPNP_MAPPED && s_ext[0] && s_extPrivate)
        snprintf(buf, (size_t)n, "The router's internet address %s is itself private (carrier-grade or double NAT): "
                 "internet guests cannot reach you; forward UDP %u on the outer router too, or ask your ISP for a public IP",
                 s_ext, (unsigned)s_extPort);
    else if (s_state == UPNP_MAPPED && !s_ext[0])
        snprintf(buf, (size_t)n, "The router did not report its internet address: look it up (\"what is my IP\") and give it to the guests");
    else if (s_state == UPNP_MAPPED || s_state == UPNP_WORKING) { buf[0] = 0; r = 0; }
    else
        snprintf(buf, (size_t)n, "For internet play forward UDP %u to %s in your router (or enable UPnP there)", (unsigned)s_port, lan);
    unlock();
    return r;
}
