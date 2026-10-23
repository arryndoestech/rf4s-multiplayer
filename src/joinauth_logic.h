/* Join approval and the session password: the pure parts (joinauth.c; DESIGN.md section 3 "Join
 * approval and the session password"). No Windows API: tests/joinauth_test.c checks all of it.
 *
 * Password check: the host puts a random 16-byte nonce into its ACCEPT reply (JoinReply.nonce); the guest
 * answers M_JOINAUTH with HMAC-SHA256(key = the password's UTF-8 bytes, "rf4mp-join-1" | nonce | guest_id
 * as 8 bytes little-endian). The password itself never crosses the network, and a recorded answer is no
 * use for another connection (another nonce). The host compares in constant time.
 * Limiter: wrong answers per address (the IP, without the port: a new connection has a new port). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "sha256.h"

#define JA_NONCE_BYTES 16
#define JA_MAC_BYTES   SHA256_BYTES
#define JA_PASSWORD_MAX 128        /* UTF-8 bytes kept of [mp] password (longer ones are cut, the same on every PC) */
#define JA_KEY_BYTES   48          /* an address key: "a.b.c.d" (or a relay channel's 240.0.x.y) */

static __inline void ja_mac(const uint8_t *pw, size_t pwLen, const uint8_t nonce[JA_NONCE_BYTES], uint64_t guestId,
                            uint8_t out[JA_MAC_BYTES])
{
    static const char tag[] = "rf4mp-join-1";
    uint8_t msg[sizeof tag - 1 + JA_NONCE_BYTES + 8];
    int i;
    memcpy(msg, tag, sizeof tag - 1);
    memcpy(msg + sizeof tag - 1, nonce, JA_NONCE_BYTES);
    for (i = 0; i < 8; i++) msg[sizeof tag - 1 + JA_NONCE_BYTES + i] = (uint8_t)(guestId >> (8 * i));
    hmac_sha256(pw, pwLen, msg, sizeof msg, NULL, 0, out);
}

/* 1 when equal; the time does not depend on where they differ */
static __inline int ja_ct_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    volatile uint8_t d = 0;
    size_t i;
    for (i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

/* "1.2.3.4:5678" -> "1.2.3.4" (the key the limiter and the decline memory use) */
static __inline void ja_addr_key(const char *addr, char out[JA_KEY_BYTES])
{
    int i;
    for (i = 0; addr && addr[i] && addr[i] != ':' && i < JA_KEY_BYTES - 1; i++) out[i] = addr[i];
    out[i] = 0;
}

/* ---- wrong passwords per address: at most JL_MAX_FAILS within JL_WINDOW_MS; times in ms (GetTickCount,
 * differences only, so the 49-day wrap does not matter) */
#define JL_SLOTS     32
#define JL_MAX_FAILS 5
#define JL_WINDOW_MS 60000u
typedef struct { char key[JA_KEY_BYTES]; uint32_t at[JL_MAX_FAILS]; int n, head; uint32_t last; int used; } JlEntry;
typedef struct { JlEntry e[JL_SLOTS]; } JlTable;

static __inline JlEntry *jl_find(JlTable *t, const char *key)
{
    int i;
    for (i = 0; i < JL_SLOTS; i++) if (t->e[i].used && !strcmp(t->e[i].key, key)) return &t->e[i];
    return NULL;
}

/* failures of this key within the window */
static __inline int jl_recent(JlTable *t, const char *key, uint32_t now)
{
    JlEntry *e = jl_find(t, key);
    int i, n = 0;
    if (!e) return 0;
    for (i = 0; i < e->n; i++) if (now - e->at[i] < JL_WINDOW_MS) n++;
    return n;
}

/* 1 = this key has used up its tries: refuse without checking */
static __inline int jl_blocked(JlTable *t, const char *key, uint32_t now) { return jl_recent(t, key, now) >= JL_MAX_FAILS; }

static __inline void jl_fail(JlTable *t, const char *key, uint32_t now)
{
    JlEntry *e = jl_find(t, key);
    int i;
    if (!e) {   /* a free entry, else the one whose last failure is the oldest */
        int pick = 0;
        for (i = 0; i < JL_SLOTS; i++) {
            if (!t->e[i].used) { pick = i; break; }
            if (now - t->e[i].last > now - t->e[pick].last) pick = i;
        }
        e = &t->e[pick];
        memset(e, 0, sizeof *e);
        e->used = 1;
        for (i = 0; key[i] && i < JA_KEY_BYTES - 1; i++) e->key[i] = key[i];
        e->key[i] = 0;
    }
    e->at[e->head] = now;
    e->head = (e->head + 1) % JL_MAX_FAILS;
    if (e->n < JL_MAX_FAILS) e->n++;
    e->last = now;
}

/* ---- rejoin tickets: a random secret the host gives a guest when it lets it in (M_JOINSTATE JS_ADMITTED),
 * one per guest id, new at every admission. A later connection of that guest id is the same game only
 * when its M_JOINAUTH proves the ticket (ja_mac keyed with it, over that connection's nonce): then it
 * joins without a prompt and may replace its own older link. A guest id alone (sent in clear in every
 * CONNECT) proves nothing. Kept for this run of the host only. */
#define JA_TICKET_BYTES 16
#define JA_TICKETS      64
typedef struct { uint64_t id; uint8_t t[JA_TICKET_BYTES]; int used; } JaTicket;
typedef struct { JaTicket e[JA_TICKETS]; int next; } JaTickets;
static __inline const JaTicket *ja_ticket_find(const JaTickets *s, uint64_t id)
{
    int i;
    for (i = 0; i < JA_TICKETS; i++) if (s->e[i].used && s->e[i].id == id) return &s->e[i];
    return NULL;
}
/* the guest id's ticket becomes t (a full table: the oldest entry makes room) */
static __inline void ja_ticket_set(JaTickets *s, uint64_t id, const uint8_t t[JA_TICKET_BYTES])
{
    JaTicket *e = (JaTicket *)ja_ticket_find(s, id);
    if (!id) return;
    if (!e) { e = &s->e[s->next]; s->next = (s->next + 1) % JA_TICKETS; }
    e->used = 1;
    e->id = id;
    memcpy(e->t, t, JA_TICKET_BYTES);
}
/* 1 = mac is the answer of this guest id's ticket over nonce (constant time) */
static __inline int ja_ticket_proves(const JaTickets *s, uint64_t id, const uint8_t nonce[JA_NONCE_BYTES], const uint8_t mac[JA_MAC_BYTES])
{
    const JaTicket *e = ja_ticket_find(s, id);
    uint8_t want[JA_MAC_BYTES];
    int ok;
    if (!e || !id) return 0;
    ja_mac(e->t, JA_TICKET_BYTES, nonce, id, want);
    ok = ja_ct_equal(want, mac, JA_MAC_BYTES);
    memset(want, 0, sizeof want);
    return ok;
}

/* ---- declined by the host's click: the same guest id or address is declined without a prompt for
 * JA_DECLINE_MS (no prompt spam from a guest that tries again at once) */
#define JA_DECLINES    16
#define JA_DECLINE_MS  60000u
typedef struct { uint64_t id; char key[JA_KEY_BYTES]; uint32_t at; int used; } JaDecline;
typedef struct { JaDecline d[JA_DECLINES]; int next; } JaDeclines;
static __inline void ja_declined_add(JaDeclines *t, uint64_t id, const char *key, uint32_t now)
{
    JaDecline *d = &t->d[t->next];
    int i;
    t->next = (t->next + 1) % JA_DECLINES;
    memset(d, 0, sizeof *d);
    d->used = 1; d->id = id; d->at = now;
    for (i = 0; key && key[i] && i < JA_KEY_BYTES - 1; i++) d->key[i] = key[i];
    d->key[i] = 0;
}
static __inline int ja_declined_recently(const JaDeclines *t, uint64_t id, const char *key, uint32_t now)
{
    int i;
    for (i = 0; i < JA_DECLINES; i++) {
        const JaDecline *d = &t->d[i];
        if (!d->used || now - d->at >= JA_DECLINE_MS) continue;
        if ((id && d->id == id) || (key && key[0] && d->key[0] && !strcmp(d->key, key))) return 1;
    }
    return 0;
}

/* A name from the network for the prompt and the toasts: at most n-1 bytes, cut at a NUL, control
 * characters as spaces, a cut UTF-8 sequence at the end dropped; empty -> fallback. */
static __inline void ja_clean_name(const char *in, int inLen, char *out, int n, const char *fallback)
{
    int i, o = 0;
    for (i = 0; i < inLen && in[i] && o < n - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        out[o++] = (char)(c < 0x20 || c == 0x7F ? ' ' : c);
    }
    out[o] = 0;
    if (o) {   /* a lead byte whose sequence was cut */
        int k = o - 1, cont = 0;
        while (k >= 0 && ((unsigned char)out[k] & 0xC0) == 0x80) { k--; cont++; }
        if (k >= 0 && ((unsigned char)out[k] & 0x80)) {
            unsigned char lead = (unsigned char)out[k];
            int need = (lead & 0xE0) == 0xC0 ? 1 : (lead & 0xF0) == 0xE0 ? 2 : (lead & 0xF8) == 0xF0 ? 3 : -1;
            if (need != cont) out[k] = 0;
        }
    }
    while (out[0] == ' ') memmove(out, out + 1, strlen(out));
    if (!out[0]) {
        for (i = 0; fallback[i] && i < n - 1; i++) out[i] = fallback[i];
        out[i] = 0;
    }
}
