/* upnp_probe: exercises src/upnp.c.
 *
 *   upnp_probe [port] [hold_seconds]   real run against this network's router: discovery, mapping,
 *                                      external address, hold, deletion, then a check that it is gone
 *   upnp_probe --selftest              parsers + a fake IGD on 127.0.0.1 (HTTP description, SOAP
 *                                      faults 725/718/606, chunked bodies, keep-alive server, renewal)
 *
 * Includes upnp.c directly so the tests can reach its static helpers and test hooks.
 */
#include "../src/upnp.c"

static void plog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static int s_fail, s_checks;
#define CHECK(c) do { s_checks++; if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail++; } } while (0)

/* ------------------------------------------------------------------ fake IGD */

enum { SC_OK, SC_CONFLICT, SC_DENIED, SC_PRIVATE };

static struct {
    SOCKET ls;
    uint16_t port;
    volatile LONG quit;
    int scenario;
    volatile LONG adds, deletes, gets, extq, pppq;
    char lastClient[32];
    unsigned lastLease;
    int mapped;
} F;

static const char *DESC =
    "<?xml version=\"1.0\"?>\r\n<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
    "<specVersion><major>1</major><minor>0</minor></specVersion>"
    "<device><deviceType>urn:schemas-upnp-org:device:InternetGatewayDevice:1</deviceType>"
    "<serviceList><service><serviceType>urn:schemas-upnp-org:service:Layer3Forwarding:1</serviceType>"
    "<controlURL>/ctl/L3F</controlURL></service></serviceList>"
    "<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANDevice:1</deviceType>"
    "<serviceList><service><serviceType>urn:schemas-upnp-org:service:WANCommonInterfaceConfig:1</serviceType>"
    "<controlURL>/ctl/CmnIfCfg</controlURL></service></serviceList>"
    "<deviceList><device><deviceType>urn:schemas-upnp-org:device:WANConnectionDevice:1</deviceType>"
    "<serviceList>\r\n"
    "<d:Service xmlns:d=\"x\"><d:ServiceType>urn:schemas-upnp-org:service:WANPPPConnection:1</d:ServiceType>"
    "<d:ControlURL> ctl/PPPConn </d:ControlURL></d:Service>\r\n"
    "<service>\r\n  <serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType>\r\n"
    "  <controlURL>ctl/IPConn?a=1&amp;b=2</controlURL>\r\n</service>"
    "</serviceList></device></deviceList></device></deviceList></device></root>\r\n";

static void fake_send(SOCKET c, int status, const char *body, int chunked)
{
    char h[256], *out;
    int bl = (int)strlen(body), hl, n = 0, off = 0, step;
    char cl[48];
    snprintf(cl, sizeof cl, chunked ? "Transfer-Encoding: chunked\r\n" : "Content-Length: %d\r\n", bl);
    hl = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: text/xml\r\nServer: fake/1.0\r\n%s\r\n", status,
                  status == 200 ? "OK" : "Internal Server Error", cl);
    out = (char *)malloc((size_t)bl * 2 + 512);
    memcpy(out, h, (size_t)hl);
    n = hl;
    if (chunked)
        for (off = 0; off < bl; off += step) {    /* odd chunk sizes */
            step = bl - off < 97 ? bl - off : 97;
            n += sprintf(out + n, "%x\r\n", step);
            memcpy(out + n, body + off, (size_t)step);
            n += step;
            n += sprintf(out + n, "\r\n");
        }
    else { memcpy(out + n, body, (size_t)bl); n += bl; }
    if (chunked) n += sprintf(out + n, "0\r\n\r\n");
    send(c, out, n, 0);
    free(out);
}

static void soap_ok(SOCKET c, const char *action, const char *inner)
{
    char b[1024];
    snprintf(b, sizeof b, "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
             "<u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:WANIPConnection:1\">%s</u:%sResponse></s:Body></s:Envelope>",
             action, inner, action);
    fake_send(c, 200, b, 0);
}

static void soap_fault(SOCKET c, int code, const char *desc)
{
    char b[1024];
    snprintf(b, sizeof b, "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body>"
             "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
             "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>%d</errorCode>"
             "<errorDescription>%s</errorDescription></UPnPError></detail></s:Fault></s:Body></s:Envelope>", code, desc);
    fake_send(c, 500, b, 1);
}

static void fake_handle(SOCKET c)
{
    char req[8192], action[64] = "", v[256], tmp[64];
    int got = 0, r;
    const char *he = NULL;
    for (;;) {
        r = recv(c, req + got, (int)sizeof req - 1 - got, 0);
        if (r <= 0) return;
        got += r;
        req[got] = 0;
        he = strstr(req, "\r\n\r\n");
        if (he) {
            int cl = hdr_value(req, he, "Content-Length", v, sizeof v) ? atoi(v) : 0;
            if (got >= (int)(he + 4 - req) + cl) break;
        }
    }
    if (!strncmp(req, "GET /igd/desc.xml ", 18)) { fake_send(c, 200, DESC, 1); goto linger; }
    if (hdr_value(req, he, "SOAPAction", v, sizeof v)) { char *h = strchr(v, '#'); if (h) { scopy(action, sizeof action, h + 1, strlen(h + 1)); if (strchr(action, '"')) *strchr(action, '"') = 0; } }
    if (!strncmp(req, "POST /igd/ctl/PPPConn ", 22)) { InterlockedIncrement(&F.pppq); soap_fault(c, 501, "Disconnected"); goto linger; }
    if (strncmp(req, "POST /igd/ctl/IPConn?a=1&b=2 ", 29)) { fake_send(c, 404, "nope", 0); return; }
    if (!strcmp(action, "GetExternalIPAddress")) {
        InterlockedIncrement(&F.extq);
        soap_ok(c, action, F.scenario == SC_PRIVATE ? "<NewExternalIPAddress>100.64.3.4</NewExternalIPAddress>"
                                                    : "<NewExternalIPAddress>203.0.113.7</NewExternalIPAddress>");
    } else if (!strcmp(action, "AddPortMapping")) {
        const char *b = he + 4;
        InterlockedIncrement(&F.adds);
        xml_text(b, b + strlen(b), "NewInternalClient", F.lastClient, sizeof F.lastClient);
        xml_text(b, b + strlen(b), "NewLeaseDuration", tmp, sizeof tmp);
        F.lastLease = (unsigned)atoi(tmp);
        if (F.scenario == SC_CONFLICT) soap_fault(c, 718, "ConflictInMappingEntry");
        else if (F.scenario == SC_DENIED) soap_fault(c, 606, "Action not authorized");
        else if (F.scenario == SC_OK && F.lastLease) soap_fault(c, 725, "OnlyPermanentLeasesSupported");
        else { F.mapped = 1; soap_ok(c, action, ""); }
    } else if (!strcmp(action, "GetSpecificPortMappingEntry")) {
        InterlockedIncrement(&F.gets);
        if (F.scenario == SC_CONFLICT) soap_ok(c, action, "<NewInternalPort>47774</NewInternalPort><NewInternalClient>192.168.1.99</NewInternalClient>");
        else if (F.mapped) { snprintf(v, sizeof v, "<NewInternalPort>47774</NewInternalPort><NewInternalClient>%s</NewInternalClient>", F.lastClient); soap_ok(c, action, v); }
        else soap_fault(c, 714, "NoSuchEntryInArray");
    } else if (!strcmp(action, "DeletePortMapping")) {
        InterlockedIncrement(&F.deletes);
        if (F.mapped) { F.mapped = 0; soap_ok(c, action, ""); } else soap_fault(c, 714, "NoSuchEntryInArray");
    } else soap_fault(c, 401, "Invalid Action");
linger:   /* behave like a keep-alive server: keep the socket until the client closes it */
    {
        DWORD to = 3000;
        setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
        recv(c, req, 1, 0);
    }
}

static DWORD WINAPI fake_thread(LPVOID a)
{
    (void)a;
    while (!F.quit) {
        fd_set rf;
        struct timeval tv = { 0, 50000 };
        SOCKET c;
        FD_ZERO(&rf);
        FD_SET(F.ls, &rf);
        if (select(0, &rf, NULL, NULL, &tv) <= 0) continue;
        c = accept(F.ls, NULL, NULL);
        if (c == INVALID_SOCKET) continue;
        fake_handle(c);
        closesocket(c);
    }
    return 0;
}

static HANDLE fake_start(void)
{
    struct sockaddr_in a;
    int len = sizeof a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    F.ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    bind(F.ls, (struct sockaddr *)&a, sizeof a);
    listen(F.ls, 8);
    getsockname(F.ls, (struct sockaddr *)&a, &len);
    F.port = ntohs(a.sin_port);
    return CreateThread(NULL, 0, fake_thread, NULL, 0, NULL);
}

static void fake_reset(int scenario)
{
    F.scenario = scenario;
    F.adds = F.deletes = F.gets = F.extq = F.pppq = 0;
    F.lastClient[0] = 0;
    F.mapped = 0;
}

static int wait_settled(int ms)
{
    ULONGLONG until = GetTickCount64() + (ULONGLONG)ms;
    while (upnp_state() == UPNP_WORKING && GetTickCount64() < until) Sleep(20);
    return upnp_state();
}

static void show(void)
{
    char b[400];
    upnp_status(b, sizeof b); printf("  | %s\n", b);
    upnp_join_address(b, sizeof b); printf("  | %s\n", b);
    if (upnp_hint(b, sizeof b)) printf("  | %s\n", b);
}

/* ------------------------------------------------------------------ selftest */

static void test_parsers(void)
{
    char out[256];
    Url b, u;
    const char *x;
    static const char ssdp[] = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\n"
                               "location:   http://192.168.1.1:5000/rootDesc.xml  \r\nSERVER: x\r\n\r\n";
    static const char notify[] = "NOTIFY * HTTP/1.1\r\nLOCATION: http://192.168.1.1:5000/rootDesc.xml\r\n\r\n";
    static const char err[] = "HTTP/1.1 404 Not Found\r\nLOCATION: http://192.168.1.1:5000/rootDesc.xml\r\n\r\n";
    char chunk[] = "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\n\r\n";
    char resp[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n";

    CHECK(ssdp_location(ssdp, (int)strlen(ssdp), out, sizeof out) && !strcmp(out, "http://192.168.1.1:5000/rootDesc.xml"));
    CHECK(!ssdp_location(notify, (int)strlen(notify), out, sizeof out));
    CHECK(!ssdp_location(err, (int)strlen(err), out, sizeof out));

    CHECK(url_parse("http://10.0.0.1:49152/desc/root.xml", &b) && !strcmp(b.host, "10.0.0.1") && b.port == 49152 && !strcmp(b.path, "/desc/root.xml"));
    CHECK(url_parse("http://router.lan", &u) && u.port == 80 && !strcmp(u.path, "/"));
    CHECK(!url_parse("https://10.0.0.1/", &u) && !url_parse("http://[fe80::1]/", &u) && !url_parse("http://h:99999/", &u));
    CHECK(url_resolve(&b, "ctl/IPConn", &u) && !strcmp(u.path, "/desc/ctl/IPConn") && u.port == 49152);
    CHECK(url_resolve(&b, "/upnp/control/WANIPConn1", &u) && !strcmp(u.path, "/upnp/control/WANIPConn1"));
    CHECK(url_resolve(&b, "http://10.0.0.1:5431/uuid:x/WANIPConnection:1", &u) && u.port == 5431 && !strcmp(u.path, "/uuid:x/WANIPConnection:1"));

    CHECK(dechunk(chunk, (int)strlen(chunk)) == 11 && !memcmp(chunk, "hello world", 11));
    CHECK(http_parse(resp, (int)strlen(resp)) == 200 && !strcmp(resp, "abc"));

    x = "<root><d:URLBase>http://1.2.3.4:80/</d:URLBase><s:SERVICE a='1'><serviceType>urn:x:WANIPConnection:1</serviceType>"
        "<CONTROLURL>\n /a?x=1&amp;y=&lt;2&gt; \n</CONTROLURL></s:SERVICE><NewRemoteHost/><e></e></root>";
    CHECK(xml_text(x, x + strlen(x), "urlbase", out, sizeof out) && !strcmp(out, "http://1.2.3.4:80/"));
    CHECK(xml_text(x, x + strlen(x), "controlURL", out, sizeof out) && !strcmp(out, "/a?x=1&y=<2>"));
    CHECK(xml_text(x, x + strlen(x), "NewRemoteHost", out, sizeof out) && !out[0]);
    CHECK(xml_text(x, x + strlen(x), "e", out, sizeof out) && !out[0]);
    CHECK(!xml_text(x, x + strlen(x), "missing", out, sizeof out));
    x = "<a><b>unterminated";
    CHECK(!xml_text(x, x + strlen(x), "b", out, sizeof out));

    CHECK(is_private("192.168.1.5") && is_private("10.1.2.3") && is_private("172.20.0.1") && is_private("100.64.3.4"));
    CHECK(!is_private("203.0.113.7") && !is_private("172.32.0.1") && !is_private("100.128.0.1") && is_private("garbage"));
}

static void test_fake_igd(void)
{
    char loc[128], why[256];
    Igd g;
    uint32_t lease;
    int r;
    ULONGLONG t0;
    HANDLE th = fake_start();
    snprintf(loc, sizeof loc, "http://127.0.0.1:%u/igd/desc.xml", (unsigned)F.port);

    /* description -> service choice: PPP answers a fault, so the IP service wins; relative URL with
     * a query and an entity; keep-alive server must not cost a timeout */
    fake_reset(SC_OK);
    t0 = GetTickCount64();
    r = igd_probe(loc, &g, why, sizeof why);
    printf("probe: %d (%llu ms) ctl %s:%u%s ext %s lan %s %s\n", r, GetTickCount64() - t0, g.ctl.host, (unsigned)g.ctl.port, g.ctl.path, g.ext, g.lan, r ? "" : why);
    CHECK(r == 1 && !strcmp(g.ctl.path, "/igd/ctl/IPConn?a=1&b=2") && !strcmp(g.ext, "203.0.113.7") && !strcmp(g.lan, "127.0.0.1"));
    CHECK(strstr(g.type, "WANIPConnection:1") != NULL && F.pppq == 1);
    CHECK(GetTickCount64() - t0 < 2000);

    /* 725 -> retried with lease 0 */
    lease = LEASE_S;
    r = igd_map(&g, 47774, &lease, why, sizeof why);
    CHECK(r == 1 && lease == 0 && F.adds == 2 && !strcmp(F.lastClient, "127.0.0.1"));
    CHECK(igd_unmap(&g, 47774) == 1 && F.deletes == 1);
    CHECK(igd_unmap(&g, 47774) == 1 && F.deletes == 2);       /* 714 counts as gone */

    /* 718 with another device's entry */
    fake_reset(SC_CONFLICT);
    lease = LEASE_S;
    r = igd_map(&g, 47774, &lease, why, sizeof why);
    printf("conflict: %d %s\n", r, why);
    CHECK(r == 0 && strstr(why, "192.168.1.99") != NULL);

    /* 606 */
    fake_reset(SC_DENIED);
    lease = LEASE_S;
    r = igd_map(&g, 47774, &lease, why, sizeof why);
    printf("denied: %d %s\n", r, why);
    CHECK(r == 0 && strstr(why, "606") != NULL && strstr(why, "enable UPnP") != NULL);

    /* the whole thread: start returns at once, mapping, status lines, stop deletes */
    s_testLocation = loc;
    s_testNoNatpmp = 1;
    fake_reset(SC_OK);
    t0 = GetTickCount64();
    CHECK(upnp_start(47774, 1, plog) == 1);
    CHECK(GetTickCount64() - t0 < 50);
    CHECK(wait_settled(10000) == UPNP_MAPPED);
    show();
    {
        char b[400];
        CHECK(upnp_join_address(b, sizeof b) == 1 && strstr(b, "203.0.113.7:47774") != NULL);
        CHECK(upnp_hint(b, sizeof b) == 0 && !b[0]);
    }
    upnp_stop();
    CHECK(F.deletes == 1 && !F.mapped && upnp_state() == UPNP_OFF);

    /* private WAN address (CGNAT), lease accepted, renewal every 300 ms */
    fake_reset(SC_PRIVATE);
    s_testRenewMs = 300;
    upnp_start(47774, 1, plog);
    CHECK(wait_settled(10000) == UPNP_MAPPED && F.lastLease == LEASE_S);
    Sleep(1100);
    show();
    {
        char b[400];
        CHECK(upnp_join_address(b, sizeof b) == 0 && strstr(b, "this network only") != NULL);
        CHECK(upnp_hint(b, sizeof b) == 1 && strstr(b, "100.64.3.4") != NULL);
    }
    printf("renewals: %ld AddPortMapping calls\n", F.adds);
    CHECK(F.adds >= 3);
    upnp_stop();
    CHECK(F.deletes == 1 && !F.mapped);
    s_testRenewMs = 0;

    /* refused -> FAILED with the reason */
    fake_reset(SC_DENIED);
    upnp_start(47774, 1, plog);
    CHECK(wait_settled(10000) == UPNP_FAILED);
    show();
    upnp_stop();

    /* nothing listening -> UNAVAILABLE + manual hint */
    s_testLocation = "http://127.0.0.1:1/desc.xml";
    upnp_start(47774, 1, plog);
    CHECK(wait_settled(10000) == UPNP_UNAVAILABLE);
    show();
    {
        char b[400];
        CHECK(upnp_hint(b, sizeof b) == 1 && strstr(b, "forward UDP 47774") != NULL);
    }
    upnp_stop();

    /* disabled */
    CHECK(upnp_start(47774, 0, plog) == 0 && upnp_state() == UPNP_OFF);
    upnp_stop();

    /* stop while the router is still being asked: the thread must not hang the caller */
    fake_reset(SC_OK);
    s_testLocation = loc;
    upnp_start(47774, 1, plog);
    t0 = GetTickCount64();
    upnp_stop();
    printf("stop during discovery: %llu ms, router left with mapping: %d\n", GetTickCount64() - t0, F.mapped);
    CHECK(GetTickCount64() - t0 < 3000 + HTTP_MS);
    Sleep(500);
    CHECK(!F.mapped);

    s_testLocation = NULL;
    s_testNoNatpmp = 0;
    F.quit = 1;
    WaitForSingleObject(th, 5000);
    closesocket(F.ls);
}

/* ------------------------------------------------------------------ real run */

static int real_run(uint16_t port, int hold)
{
    char gw[16], lan[16];
    int st, code;
    ULONGLONG t0 = GetTickCount64();
    WSADATA w;
    WSAStartup(MAKEWORD(2, 2), &w);
    printf("default route: this PC %s, gateway %s\n", local_ip_toward("8.8.8.8", lan) ? lan : "?", default_gateway(gw) ? gw : "?");
    upnp_start(port, 1, plog);
    printf("upnp_start returned after %llu ms\n", GetTickCount64() - t0);
    st = wait_settled(30000);
    printf("settled after %llu ms:\n", GetTickCount64() - t0);
    show();
    if (st == UPNP_MAPPED) {
        int kind = s_kind;
        Igd g = s_igd;
        printf("holding the mapping for %d s...\n", hold);
        Sleep((DWORD)hold * 1000);
        upnp_stop();
        if (kind == KIND_UPNP) {
            char who[64];
            int r = igd_get_entry(&g, port, who, sizeof who, &code);
            printf("after stop: GetSpecificPortMappingEntry -> %s\n", r == 1 ? "still there!" : r == 0 && code == 714 ? "gone (714)" : r == 0 ? "fault" : "no answer");
        }
    } else
        upnp_stop();
    WSACleanup();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--selftest")) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        test_parsers();
        test_fake_igd();
        printf("%s: %d checks, %d failed\n", s_fail ? "FAILED" : "PASSED", s_checks, s_fail);
        return s_fail != 0;
    }
    return real_run((uint16_t)(argc > 1 ? atoi(argv[1]) : 47774), argc > 2 ? atoi(argv[2]) : 5);
}
