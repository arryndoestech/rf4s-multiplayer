/* Join approval and the session password (DESIGN.md section 3 "Join approval and the session password").
 * See joinauth.h for the flow and joinauth_logic.h for the pure parts (HMAC, limiter, memories).
 *
 * Threads: joinauth_host_fill_reply runs on the network thread (mp.c accept_guest); the prompt functions
 * on the overlay's (the swap hook); everything else on the game thread. s_cs guards what they share. */
#define WIN32_LEAN_AND_MEAN
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "joinauth.h"
#include "joinauth_logic.h"
#include "proto.h"
#include "net.h"
#include "hud.h"

void mp_log(const char *fmt, ...);

#define JA_AUTH_MS    20000u     /* a pending guest's password answer must come within this */
#define JA_ASK_MS     60000u     /* the host's answer; then declined by itself */
#define JA_CLOSE_MS   3000u      /* a refusal: the link is dropped this long after M_JOINSTATE, which arrives first */
#define JA_HOLD_MSGS  64         /* reliable messages of a pending guest kept for after its admission */
#define JA_HOLD_BYTES (256 * 1024)

enum { PS_FREE, PS_AUTH, PS_ASK, PS_CLOSING, PS_DROPPED };

typedef struct HeldMsg { struct HeldMsg *next; int len; uint8_t data[1]; } HeldMsg;
typedef struct {
    int      state;               /* PS_*; PS_FREE = no guest here, or one that is in */
    uint64_t guestId;
    char     name[32], addr[64], key[JA_KEY_BYTES];
    int      relayed;
    uint8_t  nonce[JA_NONCE_BYTES];
    uint8_t  blob[sizeof(JoinBlob)];
    int      blobLen;
    DWORD    since, deadline;
    unsigned serial;              /* the prompt's id */
    volatile LONG answer;         /* the prompt's answer: 0 none yet, 1 accept, 2 decline */
    HeldMsg *head, *tail;
    int      heldN, heldBytes, heldDropped;
    int      in;                  /* let in, and its link has not ended yet (a player of the session) */
} Pend;

static CRITICAL_SECTION s_cs;
static int      s_init, s_isHost, s_ask = 1;
static Pend     s_p[MAX_PEERS];
static uint8_t  s_nonce[MAX_PEERS][JA_NONCE_BYTES];   /* the ACCEPT reply's, per peer (network thread) */
static uint8_t  s_pw[JA_PASSWORD_MAX];
static int      s_pwLen, s_hasPw;
static char     s_ini[MAX_PATH];
static unsigned s_serial;
static JlTable  s_limit;      /* wrong passwords per address */
static JaTickets s_tickets;   /* the rejoin ticket of every guest id let in during this run */
static uint8_t  s_myTicket[JA_TICKET_BYTES];   /* guest: the ticket the host gave this game */
static int      s_haveTicket;
static char     s_ticketPath[MAX_PATH];
static JaDeclines s_declined; /* declined by a click: declined again without a prompt for a minute */
static joinauth_admit_fn  s_admit;
static joinauth_replay_fn s_replay;

/* ------------------------------------------------------------------ setup */

typedef BOOLEAN (WINAPI *GenRandomFn)(PVOID, ULONG);
static GenRandomFn s_genRandom;   /* advapi32 SystemFunction036 (RtlGenRandom; Wine has it too) */

static void random_bytes(uint8_t *out, int n)
{
    static uint64_t ctr;
    LARGE_INTEGER q;
    uint8_t seed[48], h[SHA256_BYTES];
    int i;
    if (s_genRandom && s_genRandom(out, (ULONG)n)) return;
    for (i = 0; i < n; i += SHA256_BYTES) {   /* no system RNG: hash counters (unguessable enough for a nonce) */
        QueryPerformanceCounter(&q);
        ctr++;
        memcpy(seed, &q, 8); memcpy(seed + 8, &ctr, 8);
        *(DWORD *)(seed + 16) = GetTickCount(); *(DWORD *)(seed + 20) = GetCurrentProcessId();
        *(DWORD *)(seed + 24) = GetCurrentThreadId(); memcpy(seed + 28, &out, sizeof out);
        memcpy(seed + 36, s_nonce[0], 12);
        sha256(seed, sizeof seed, h);
        memcpy(out + i, h, (size_t)(n - i < SHA256_BYTES ? n - i : SHA256_BYTES));
        memcpy(s_nonce[0], h + 20, 12);   /* slot 0 (the host itself) is never a guest's: a mixing pool */
    }
}

/* [mp] password (RF4MP_PASSWORD overrides it), read as UTF-16 and kept as UTF-8, so the key bytes do not
 * depend on the PC's code page; at most JA_PASSWORD_MAX bytes (cut the same way on every PC). */
static void read_password(const char *ini)
{
    wchar_t w[512], iniW[MAX_PATH];
    char u[1536];
    DWORD n = GetEnvironmentVariableW(L"RF4MP_PASSWORD", w, 512);
    int len;
    if (!n || n >= 512) {
        w[0] = 0;
        if (MultiByteToWideChar(CP_ACP, 0, ini, -1, iniW, MAX_PATH) > 0)
            GetPrivateProfileStringW(L"mp", L"password", L"", w, 512, iniW);
    }
    len = WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, NULL, NULL);
    len = len > 0 ? len - 1 : 0;
    if (len > JA_PASSWORD_MAX) len = JA_PASSWORD_MAX;
    memcpy(s_pw, u, (size_t)len);
    s_pwLen = len;
    s_hasPw = len > 0;
    SecureZeroMemory(w, sizeof w);
    SecureZeroMemory(u, sizeof u);
}

void joinauth_init(const char *ini, int isHost, joinauth_admit_fn admit, joinauth_replay_fn replay)
{
    char v[16];
    HMODULE adv = LoadLibraryA("advapi32.dll");
    if (!s_init) InitializeCriticalSection(&s_cs);
    s_genRandom = adv ? (GenRandomFn)GetProcAddress(adv, "SystemFunction036") : NULL;
    snprintf(s_ini, sizeof s_ini, "%s", ini ? ini : "");
    s_isHost = isHost;
    s_admit = admit;
    s_replay = replay;
    read_password(s_ini);
    if (!GetEnvironmentVariableA("RF4MP_ASK_JOIN", v, sizeof v)) GetPrivateProfileStringA("mp", "ask_join", "1", v, sizeof v, s_ini);
    s_ask = atoi(v) != 0;
    s_init = 1;
    if (isHost) mp_log("join approval: %s; %s", s_ask ? "the host is asked before a new player joins" : "new players join without asking",
                       s_hasPw ? "a session password is set" : "no session password");
    else if (s_hasPw) mp_log("join: a session password is set (answered when the host asks for it)");
}

int joinauth_is_host(void)       { return s_init && s_isHost; }
int joinauth_ask(void)           { return s_ask; }
int joinauth_has_password(void)  { return s_hasPw; }
int joinauth_password(uint8_t *out, int cap)   /* netcrypt: the handshake mixes it into its keys (net.c) */
{
    int n = s_pwLen < cap ? s_pwLen : cap;
    if (n > 0) memcpy(out, s_pw, (size_t)n);
    return n > 0 ? n : 0;
}

void joinauth_set_ask(int on)
{
    on = on != 0;
    if (on == s_ask) return;
    s_ask = on;
    if (s_ini[0]) WritePrivateProfileStringA("mp", "ask_join", on ? "1" : "0", s_ini);
    mp_log("join approval: %s", on ? "ask before a new player joins" : "new players join without asking");
}

/* ------------------------------------------------------------------ host */

static void free_held(Pend *p)
{
    while (p->head) { HeldMsg *n = p->head->next; free(p->head); p->head = n; }
    p->tail = NULL;
    p->heldN = p->heldBytes = p->heldDropped = 0;
}

static void send_state(int peer, int state, int code, int secs, const char *why)
{
    MsgJoinState m;
    memset(&m, 0, sizeof m);
    m.type = M_JOINSTATE;
    m.state = (uint8_t)state;
    m.code = (uint8_t)code;
    m.secs = (uint8_t)(secs > 255 ? 255 : secs < 0 ? 0 : secs);
    snprintf(m.why, sizeof m.why, "%s", why ? why : "");
    net_send(peer, 1, &m, sizeof m);   /* not through mp.c send_to: it holds everything back from a pending guest */
}

void joinauth_host_fill_reply(int peer, uint8_t *auth, uint8_t nonce[JA_NONCE_BYTES])
{
    if (!s_init || peer < 1 || peer >= MAX_PEERS) return;
    EnterCriticalSection(&s_cs);
    random_bytes(s_nonce[peer], JA_NONCE_BYTES);
    memcpy(nonce, s_nonce[peer], JA_NONCE_BYTES);
    *auth = (uint8_t)((s_hasPw ? JR_PASSWORD : 0) | (s_ask ? JR_ASK : 0));
    LeaveCriticalSection(&s_cs);
}

static void refuse(int peer, int code, const char *why)
{
    Pend *p = &s_p[peer];
    send_state(peer, JS_DENIED, code, 0, why);
    EnterCriticalSection(&s_cs);
    p->state = PS_CLOSING;
    p->deadline = GetTickCount() + JA_CLOSE_MS;
    free_held(p);
    LeaveCriticalSection(&s_cs);
    mp_log("join: player %d (%s, id %016llX, %s) refused: %s", peer + 1, p->name, (unsigned long long)p->guestId, p->addr, why);
}

/* the guest is in: a new rejoin ticket for its guest id goes with JS_ADMITTED, mp.c sends it the world,
 * then gets what it sent meanwhile */
static void admit_now(int peer)
{
    Pend *p = &s_p[peer];
    HeldMsg *h;
    MsgJoinState m;
    EnterCriticalSection(&s_cs);
    p->state = PS_FREE;
    p->in = 1;
    memset(&m, 0, sizeof m);
    m.type = M_JOINSTATE;
    m.state = JS_ADMITTED;
    random_bytes(m.ticket, JA_TICKET_BYTES);
    ja_ticket_set(&s_tickets, p->guestId, m.ticket);
    h = p->head;
    p->head = p->tail = NULL;
    if (p->heldDropped) mp_log("join: player %d sent %d more messages while waiting than are kept; those were dropped", peer + 1, p->heldDropped);
    p->heldN = p->heldBytes = p->heldDropped = 0;
    LeaveCriticalSection(&s_cs);
    net_send(peer, 1, &m, sizeof m);
    SecureZeroMemory(&m, sizeof m);
    if (s_admit) s_admit(peer, p->blob, p->blobLen);
    while (h) {
        HeldMsg *n = h->next;
        if (s_replay) s_replay(peer, h->data, h->len);
        free(h);
        h = n;
    }
}

/* after the password (or without one): in now, refused, or the prompt. proven: the guest answered the
 * rejoin ticket of its guest id (the same game the host let in before). 1 = in now (the caller admits). */
static int decide(int peer, int proven)
{
    Pend *p = &s_p[peer];
    DWORD now = GetTickCount();
    int j, other = 0;
    for (j = 1; j < MAX_PEERS; j++) if (j != peer && s_p[j].in && p->guestId && s_p[j].guestId == p->guestId) other = j;
    if (proven) {
        if (other) {   /* its own older link (a restart, a new address): it goes now, this one replaces it */
            mp_log("join: player %d (%s) proved its ticket; its older link (player %d) is dropped", peer + 1, p->name, other + 1);
            net_drop(other, NET_BYE_REPLACED);
        } else mp_log("join: player %d (%s) joins without asking: let in before during this run (ticket proved)", peer + 1, p->name);
        return 1;
    }
    if (other) {   /* a guest id is no proof: never let a second game take a player's place or drop its link */
        refuse(peer, JD_IN_SESSION, "a player with your identity is already in the session");
        hud_toastf("%s could not join: that player is already here", p->name);
        return 0;
    }
    if (!s_ask) {
        mp_log("join: player %d (%s) joins (asking is off)", peer + 1, p->name);
        return 1;
    }
    if (ja_declined_recently(&s_declined, p->guestId, p->key, now)) {
        refuse(peer, JD_RECENT, "the host declined you a moment ago - wait a minute");
        return 0;
    }
    EnterCriticalSection(&s_cs);
    p->state = PS_ASK;
    p->deadline = now + JA_ASK_MS;
    p->serial = ++s_serial;
    p->answer = 0;
    LeaveCriticalSection(&s_cs);
    send_state(peer, JS_WAITING, 0, (int)(JA_ASK_MS / 1000), "");
    mp_log("join: player %d (%s, id %016llX, %s) asks to join; waiting for the host's answer (%u s)", peer + 1, p->name,
           (unsigned long long)p->guestId, p->addr, JA_ASK_MS / 1000);
    hud_toastf("%s wants to join - press F9 to answer", p->name);
    return 0;
}

int joinauth_host_connect(int peer, const uint8_t *blob, int len)
{
    const JoinBlob *b = (const JoinBlob *)blob;
    Pend *p;
    int full = blob && len >= (int)sizeof *b;
    if (!s_init || !s_isHost || peer < 1 || peer >= MAX_PEERS) return 1;
    p = &s_p[peer];
    EnterCriticalSection(&s_cs);
    free_held(p);
    memset(p, 0, sizeof *p);
    memcpy(p->nonce, s_nonce[peer], JA_NONCE_BYTES);
    LeaveCriticalSection(&s_cs);
    p->guestId = full ? b->guestId : 0;
    ja_clean_name(full ? b->name : "", full ? (int)sizeof b->name : 0, p->name, sizeof p->name, "A player");
    p->blobLen = blob && len > 0 ? (len < (int)sizeof p->blob ? len : (int)sizeof p->blob) : 0;
    if (p->blobLen) memcpy(p->blob, blob, (size_t)p->blobLen);
    p->relayed = net_peer_addr(peer, p->addr, sizeof p->addr) == 2;
    if (!p->addr[0]) strcpy(p->addr, "?");
    ja_addr_key(p->addr, p->key);
    if (p->relayed) snprintf(p->addr, sizeof p->addr, "through the relay");
    p->since = GetTickCount();
    EnterCriticalSection(&s_cs);   /* every guest of this protocol answers the nonce at once (M_JOINAUTH) */
    p->state = PS_AUTH;
    p->deadline = p->since + JA_AUTH_MS;
    LeaveCriticalSection(&s_cs);
    mp_log("join: player %d (%s, id %016llX, %s) connected; waiting for its answer%s", peer + 1, p->name,
           (unsigned long long)p->guestId, p->addr, s_hasPw ? " (session password)" : "");
    return 0;
}

static void check_answer(int peer, const uint8_t *msg, int len)
{
    static DWORD lastLockLog;
    Pend *p = &s_p[peer];
    const MsgJoinAuth *m = (const MsgJoinAuth *)msg;
    uint8_t want[JA_MAC_BYTES];
    DWORD now = GetTickCount();
    int ok;
    if (jl_blocked(&s_limit, p->key, now)) {   /* not even checked: no more guesses this minute */
        if (now - lastLockLog > 10000) { lastLockLog = now; mp_log("join: %s has had %d wrong passwords within a minute; refusing its tries for now", p->key, JL_MAX_FAILS); }
        refuse(peer, JD_LOCKED, "too many wrong passwords - wait a minute");
        return;
    }
    if (len < (int)sizeof *m) {
        refuse(peer, JD_NO_ANSWER, "the join answer was not understood (same mod version?)");
        return;
    }
    if (s_hasPw) {
        if (!(m->flags & JA_HAS_PASSWORD)) {
            refuse(peer, JD_NO_PASSWORD, "the host has a session password: enter it in the launcher");
            hud_toastf("%s could not join: no password", p->name);
            return;
        }
        ja_mac(s_pw, (size_t)s_pwLen, p->nonce, p->guestId, want);
        ok = ja_ct_equal(want, m->mac, JA_MAC_BYTES);
        SecureZeroMemory(want, sizeof want);
        if (!ok) {
            jl_fail(&s_limit, p->key, now);
            mp_log("join: wrong session password from %s (%d of %d tries within a minute)", p->key, jl_recent(&s_limit, p->key, now), JL_MAX_FAILS);
            refuse(peer, JD_WRONG_PASSWORD, "wrong session password");
            hud_toastf("%s could not join: wrong password", p->name);
            return;
        }
        mp_log("join: player %d (%s): session password ok", peer + 1, p->name);
    }
    if (decide(peer, (m->flags & JA_HAS_TICKET) && ja_ticket_proves(&s_tickets, p->guestId, p->nonce, m->tmac))) admit_now(peer);
}

static void hold(Pend *p, int peer, const uint8_t *msg, int len)
{
    HeldMsg *h;
    if (p->heldN >= JA_HOLD_MSGS || p->heldBytes + len > JA_HOLD_BYTES || !(h = (HeldMsg *)malloc(sizeof *h + (size_t)len))) {
        if (!p->heldDropped++) mp_log("join: player %d sends a lot while it waits to be let in; the rest is dropped", peer + 1);
        return;
    }
    h->next = NULL;
    h->len = len;
    memcpy(h->data, msg, (size_t)len);
    EnterCriticalSection(&s_cs);
    if (p->tail) p->tail->next = h; else p->head = h;
    p->tail = h;
    p->heldN++;
    p->heldBytes += len;
    LeaveCriticalSection(&s_cs);
}

int joinauth_host_gate(int peer, const uint8_t *msg, int len, int reliable)
{
    Pend *p;
    if (!s_init || !s_isHost || peer < 1 || peer >= MAX_PEERS || !msg || len < 1) return 0;
    p = &s_p[peer];
    if (msg[0] == M_JOINAUTH) {   /* never mp.c's; a repeat is ignored */
        if (p->state == PS_AUTH) check_answer(peer, msg, len);
        return 1;
    }
    if (p->state == PS_FREE) return 0;
    if ((p->state == PS_AUTH || p->state == PS_ASK) && reliable) hold(p, peer, msg, len);   /* unreliable ones are stale by then */
    return 1;
}

int joinauth_host_disconnect(int peer)
{
    Pend *p;
    int was;
    if (!s_init || !s_isHost || peer < 1 || peer >= MAX_PEERS) return 0;
    p = &s_p[peer];
    EnterCriticalSection(&s_cs);
    was = p->state != PS_FREE;
    p->in = 0;   /* its link ended: it is no session player any more */
    if (was && p->state != PS_CLOSING && p->state != PS_DROPPED)
        mp_log("join: player %d (%s) left before it was let in", peer + 1, p->name);
    if (was && p->state == PS_ASK) hud_toastf("%s stopped asking to join", p->name);
    free_held(p);
    p->state = PS_FREE;
    LeaveCriticalSection(&s_cs);
    return was;
}

int joinauth_host_pending(int peer)
{
    return s_init && s_isHost && peer >= 1 && peer < MAX_PEERS && s_p[peer].state != PS_FREE;
}

void joinauth_tick(void)
{
    DWORD now = GetTickCount();
    int i;
    if (!s_init || !s_isHost) return;
    for (i = 1; i < MAX_PEERS; i++) {
        Pend *p = &s_p[i];
        LONG a;
        switch (p->state) {
        case PS_AUTH:
            if ((LONG)(now - p->deadline) >= 0) refuse(i, JD_NO_ANSWER, "no join answer arrived (same mod version?)");
            break;
        case PS_ASK:
            a = InterlockedExchange(&p->answer, 0);
            if (a == 1) {
                mp_log("join: the host let player %d (%s) in", i + 1, p->name);
                admit_now(i);
            } else if (a == 2) {
                ja_declined_add(&s_declined, p->guestId, p->key, now);
                refuse(i, JD_DECLINED, "the host declined");
                hud_toastf("Declined %s", p->name);
            } else if ((LONG)(now - p->deadline) >= 0) {
                refuse(i, JD_TIMEOUT, "the host did not answer in time - try again later");
                hud_toastf("%s was not let in: no answer within %u s", p->name, JA_ASK_MS / 1000);
            }
            break;
        case PS_CLOSING:   /* M_JOINSTATE went out first; the link goes now (its DISCONNECT clears the state) */
            if ((LONG)(now - p->deadline) >= 0) {
                EnterCriticalSection(&s_cs); p->state = PS_DROPPED; LeaveCriticalSection(&s_cs);
                net_drop(i, NET_BYE_REMOTE);
            }
            break;
        default:
            break;
        }
    }
}

int joinauth_prompt(JoinPrompt *out)
{
    DWORD now = GetTickCount();
    int i, best = -1, n = 0;
    if (!s_init || !s_isHost) return 0;
    EnterCriticalSection(&s_cs);
    for (i = 1; i < MAX_PEERS; i++) {
        if (s_p[i].state != PS_ASK || s_p[i].answer) continue;
        n++;
        if (best < 0 || s_p[i].serial < s_p[best].serial) best = i;
    }
    if (best > 0 && out) {
        Pend *p = &s_p[best];
        LONG left = (LONG)(p->deadline - now);
        memset(out, 0, sizeof *out);
        out->serial = p->serial;
        memcpy(out->name, p->name, sizeof out->name);
        memcpy(out->addr, p->addr, sizeof out->addr);
        out->secsLeft = left > 0 ? (int)((left + 999) / 1000) : 0;
        out->more = n - 1;
    }
    LeaveCriticalSection(&s_cs);
    return best > 0;
}

void joinauth_prompt_answer(unsigned serial, int accept)
{
    int i;
    if (!s_init) return;
    EnterCriticalSection(&s_cs);
    for (i = 1; i < MAX_PEERS; i++)
        if (s_p[i].state == PS_ASK && s_p[i].serial == serial && !s_p[i].answer) InterlockedExchange(&s_p[i].answer, accept ? 1 : 2);
    LeaveCriticalSection(&s_cs);
}

/* ------------------------------------------------------------------ guest */

void joinauth_guest_ticket_file(const char *path)
{
    HANDLE f;
    DWORD got = 0;
    snprintf(s_ticketPath, sizeof s_ticketPath, "%s", path ? path : "");
    s_haveTicket = 0;
    if (!s_ticketPath[0]) return;
    f = CreateFileA(s_ticketPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    if (ReadFile(f, s_myTicket, JA_TICKET_BYTES, &got, NULL) && got == JA_TICKET_BYTES) s_haveTicket = 1;
    CloseHandle(f);
}

static void save_ticket(const uint8_t *t)
{
    HANDLE f;
    DWORD put = 0;
    memcpy(s_myTicket, t, JA_TICKET_BYTES);
    s_haveTicket = 1;
    if (!s_ticketPath[0]) return;
    f = CreateFileA(s_ticketPath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    WriteFile(f, t, JA_TICKET_BYTES, &put, NULL);
    CloseHandle(f);
}

void joinauth_guest_connected(const void *reply, int replyLen, uint64_t guestId)
{
    const JoinReply *r = (const JoinReply *)reply;
    MsgJoinAuth m;
    if (!reply || replyLen < (int)sizeof *r) return;   /* an older host's reply (it refused this protocol anyway) */
    memset(&m, 0, sizeof m);
    m.type = M_JOINAUTH;
    if (s_hasPw) {
        m.flags |= JA_HAS_PASSWORD;
        ja_mac(s_pw, (size_t)s_pwLen, r->nonce, guestId, m.mac);
    }
    if (s_haveTicket) {   /* the host's proof that this is the game it let in before (joinauth_logic.h) */
        m.flags |= JA_HAS_TICKET;
        ja_mac(s_myTicket, JA_TICKET_BYTES, r->nonce, guestId, m.tmac);
    }
    if (r->auth & JR_PASSWORD) mp_log(s_hasPw ? "join: the host has a session password; answered with this PC's"
                                               : "join: the host has a session password and none is set here ([mp] password)");
    net_send(0, 1, &m, sizeof m);
    SecureZeroMemory(&m, sizeof m);
}

int joinauth_guest_state(const uint8_t *msg, int len, char *why, int n)
{
    MsgJoinState m;
    if (why && n > 0) why[0] = 0;
    if (!msg || len < 4 || msg[0] != M_JOINSTATE) return 0;
    memset(&m, 0, sizeof m);
    memcpy(&m, msg, (size_t)(len < (int)sizeof m ? len : (int)sizeof m));
    if (m.state == JS_WAITING) {
        mp_log("join: waiting for the host to let this player in (up to %u s)", m.secs);
        return JS_WAITING;
    }
    if (m.state == JS_ADMITTED) {
        static const uint8_t none[JA_TICKET_BYTES] = { 0 };
        if (len >= (int)sizeof m && memcmp(m.ticket, none, sizeof none)) save_ticket(m.ticket);   /* for the next connection */
        SecureZeroMemory(&m, sizeof m);
        mp_log("join: the host let this player in");
        return JS_ADMITTED;
    }
    if (m.state == JS_DENIED) {
        char w[sizeof m.why];
        ja_clean_name(m.why, (int)sizeof m.why, w, sizeof w, "the host refused");
        if (why && n > 0) snprintf(why, (size_t)n, "%s", w);
        mp_log("join: refused by the host: %s (code %u)", w, m.code);
        return JS_DENIED;
    }
    return 0;
}
