/* Offline checks of events.c's pure pieces (the festival days, DESIGN.md section 13): the scene scan's op flags,
 * the judged-contest "results still due" rule and the game-day key. events.c is compiled in with stubs for
 * the mod functions it calls; nothing here touches a game. */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

uint8_t *g_base;
void mp_log(const char *fmt, ...) { (void)fmt; }
int hook_call(uint32_t a, uint32_t b, void *c) { (void)a; (void)b; (void)c; return 0; }
int patch_bytes(uint32_t a, const uint8_t *e, const uint8_t *w, int n, const char *what) { (void)a; (void)e; (void)w; (void)n; (void)what; return 0; }
static uint32_t t_now;   /* the frame clock (0 unless a test moves it) */
uint32_t mp_tick(void) { return t_now; }
int mp_is_host(void) { return 1; }
int mp_session_running(void) { return 0; }
int mp_player_index(void) { return 0; }
int mp_player_room(int i) { (void)i; return -1; }
int monsters_boss_fight_state(void) { return 0; }
void mp_lock_send(int p, const void *m, int l) { (void)p; (void)m; (void)l; }
void hud_toast(const char *s) { (void)s; }
int relations_hosts_town_event(int bank) { (void)bank; return 0; }   /* relations.c (host-only banks 107..143) */
void relations_town_event_refused(int bank) { (void)bank; }
#include "../src/events.c"

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void test_scan(void)
{
    /* entry 0: CALL 0x10; RET.  0x10: action 569 (1 arg); action 462 (0 args); RET.  0x30: action 559; RET */
    static uint8_t b[0x40];
    memset(b, 0, sizeof b);
    put16(b + 0, 0xFFFE); put16(b + 2, 0x10); put16(b + 4, 0xFFFF);
    put16(b + 0x10, 569); put16(b + 0x12, 1); put16(b + 0x14, 0);
    put16(b + 0x16, 462); put16(b + 0x18, 0);
    put16(b + 0x1A, 0xFFFF);
    put16(b + 0x30, 559); put16(b + 0x32, 0); put16(b + 0x34, 0xFFFF);
    CHECK((scan_scene(b, sizeof b, 0) & ~SC_OPS) == (SC_FESRANK | SC_REWARD), "scan: op 569 behind a CALL is SC_FESRANK (and 462 SC_REWARD)");
    CHECK((scan_scene(b, sizeof b, 0x30) & ~SC_OPS) == SC_FESTIVAL, "scan: op 559 alone is SC_FESTIVAL");
    CHECK((scan_scene(b, sizeof b, 0) & SC_OPS) == SC_OTHEROP, "scan: ops other than 443 are SC_OTHEROP");
    CHECK((SC_FESRANK & (SC_SUBEV | SC_FESTIVAL | SC_REWARD | SC_SPAWN | SC_DONE)) == 0, "scan: SC_FESRANK is its own bit");
}

/* a leave scene of the Rune Prana kind: SetFlagBit(504, 0, 0, 0); SetFlagBit(503, 0, 0, 0); RET (args are
 * expression offsets; only the op matters to the scan) - and one of the flag-99 kind (GetFlagBit, BR_Z, CALL) */
static void test_leave_scan(void)
{
    static uint8_t b[0x60];
    memset(b, 0, sizeof b);
    put16(b + 0, 443); put16(b + 2, 4); put16(b + 12, 443); put16(b + 14, 4); put16(b + 24, 0xFFFF);
    put16(b + 0x30, 445); put16(b + 0x32, 1); put16(b + 0x36, 0xFFF8); put16(b + 0x38, 0); put16(b + 0x3A, 0x50);
    put16(b + 0x3C, 443); put16(b + 0x3E, 4); put16(b + 0x48, 0xFFFF); put16(b + 0x50, 0xFFFF);
    CHECK(scan_scene(b, sizeof b, 0) == SC_SETFLAG, "leave scan: only SetFlagBit -> SC_SETFLAG alone");
    CHECK(scan_scene(b, sizeof b, 0x30) == (SC_SETFLAG | SC_OTHEROP), "leave scan: GetFlagBit too -> not a flag-reset-only scene");
}

static void test_leave_diff(void)
{
    uint8_t before[8] = { 0, 0x18, 0, 0xFF, 0, 0, 0, 0 }, after[8], live[8];
    uint16_t off[4]; uint8_t mask[4], val[4];
    int n;
    memcpy(after, before, sizeof after);
    after[1] &= (uint8_t)~0x10; after[1] &= (uint8_t)~0x08;   /* SetFlagBit(504, 0), SetFlagBit(503, 0) in one byte */
    after[3] = 0x7F;
    n = lv_diff(before, after, 8, off, mask, val, 4);
    CHECK(n == 2 && off[0] == 1 && mask[0] == 0x18 && val[0] == 0 && off[1] == 3 && mask[1] == 0x80 && val[1] == 0,
          "leave diff: changed bits per byte with their new values");
    CHECK(lv_diff(before, before, 8, off, mask, val, 4) == 0, "leave diff: nothing changed");
    CHECK(lv_diff(before, after, 8, off, mask, val, 1) == -1, "leave diff: more bytes than room -> -1");
    memcpy(live, before, sizeof live);
    live[1] |= 0x01; live[3] = 0xFF;                          /* other bits of those bytes changed meanwhile */
    lv_apply(live, 8, off, mask, val, n);
    CHECK(live[1] == 0x01 && live[3] == 0x7F, "leave apply: only the scene's bits are written");
}

static void test_judged(void)
{
    CHECK(fes_judged_waiting(8, 1, 2, 17), "judged: fishing entrant, another player's results over, 17:xx -> phase 1");
    CHECK(fes_judged_waiting(11, 1, 2, 9), "judged: fish variety entrant, status 2 early -> phase 1");
    CHECK(!fes_judged_waiting(8, 1, 2, 18), "judged: 18:00 closes the festival on every PC");
    CHECK(!fes_judged_waiting(8, 0, 2, 17), "judged: not entered (or own results done) -> the after lines");
    CHECK(!fes_judged_waiting(8, 1, 1, 17), "judged: status 1 needs nothing");
    CHECK(!fes_judged_waiting(12, 1, 2, 17), "judged: crop / dish / craft hand-ins do not depend on the phase");
    CHECK(!fes_judged_waiting(7, 1, 2, 17), "judged: arena contests have the lobby");
}

static void test_day_key(void)
{
    int32_t a = fes_day_key(10, 1, 2, 5), b = fes_day_key(10, 1, 2, 6), c = fes_day_key(11, 1, 2, 0);
    CHECK(a + 1 == b, "day key: 6:00 starts the day");
    CHECK(c == b, "day key: 0:00..5:59 still belongs to the day before");
    CHECK(fes_day_key(1, 2, 2, 6) == fes_day_key(30, 1, 2, 6) + 1, "day key: season change");
    CHECK(fes_day_key(1, 0, 3, 6) == fes_day_key(30, 3, 2, 6) + 1, "day key: year change");
    CHECK(fes_day_key(1, 0, 3, 3) == fes_day_key(30, 3, 2, 6), "day key: the night after Winter 30");
}

/* a refused one-shot story prompt (game event 18: the apple pie in chapter 9) is kept and queued again */
static int t_lose;   /* the fake original: its scene start was refused */
static char __fastcall t_probe(void *ctx, const uint8_t *entry) { (void)ctx; (void)entry; if (t_lose) s_k18Lost = 1; return 1; }

static void test_kind18(void)
{
    const uint64_t ev = 0x10012;   /* kind 18, byte 2 = 1 (type 57) */
    uint64_t q;
    uint8_t *img = (uint8_t *)calloc(1, 0xF00000);
    if (!img) { CHECK(0, "kind18: no memory"); return; }
    g_base = img;
    RF4V(void *, RVA_g_gameMainTask) = img;   /* a game is running (scene_idle) */
    s_origK18 = t_probe;
    t_now = 1000;
    memcpy(&q, &ev, 8);
    t_lose = 0;
    kind18_hook(NULL, (const uint8_t *)&q);
    CHECK(!s_k18.on, "kind18: a prompt that ran is not kept");
    t_lose = 1;
    kind18_hook(NULL, (const uint8_t *)&q);
    CHECK(s_k18.on && s_k18.ev == ev, "kind18: a refused prompt is kept");
    CHECK(!s_inK18 && !s_k18Lost, "kind18: the hook's flags are put back");
    tick_k18();
    CHECK(RF4V(uint64_t, RVA_g_gameEventQueue) == 0, "kind18: not queued again before K18_GAP");
    t_now += K18_GAP;
    tick_k18();
    CHECK(RF4V(uint64_t, RVA_g_gameEventQueue) == ev && !s_k18.on, "kind18: queued again at the queue head once idle");
    kind18_hook(NULL, (const uint8_t *)&q);   /* refused again: the first loss's time is kept */
    CHECK(s_k18.on && s_k18.tries == 1, "kind18: a second loss of the same prompt counts on");
    t_now += K18_GAP;
    tick_k18();
    CHECK(s_k18.on, "kind18: not queued while the queue head is taken");
    RF4V(uint64_t, RVA_g_gameEventQueue) = 0;
    tick_k18();
    CHECK(!s_k18.on && s_k18.tries == 2 && RF4V(uint64_t, RVA_g_gameEventQueue) == ev, "kind18: queued again once the head is free");
    RF4V(uint64_t, RVA_g_gameEventQueue) = 0;
    kind18_hook(NULL, (const uint8_t *)&q);
    t_now += K18_MAX;
    tick_k18();
    CHECK(!s_k18.on && RF4V(uint64_t, RVA_g_gameEventQueue) == 0, "kind18: dropped when too old");
    kind18_hook(NULL, (const uint8_t *)&q);
    events_reset();
    CHECK(!s_k18.on, "kind18: a world reset drops it");
    t_lose = 0;
    t_now = 0;
    g_base = NULL;
    free(img);
}

int main(void)
{
    test_kind18();
    test_scan();
    test_leave_scan();
    test_leave_diff();
    test_judged();
    test_day_key();
    if (fails) { printf("events_test: %d FAILED\n", fails); return 1; }
    printf("events_test: ALL OK\n");
    return 0;
}
