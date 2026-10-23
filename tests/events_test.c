/* Offline checks of events.c's pure pieces (DESIGN.md section 13): the scene scan's op flags, the judged-contest
 * "results still due" rule, the game-day key, the kept one-shot game events (18 / 26 / 27 / 28), the deferred map
 * scene list, the town-event owner rule, pay-once, and sleep.h's hold rule (scene sleeps, decision 2). events.c
 * is compiled in with stubs for the mod functions it calls; a zeroed buffer stands in for the game's memory. */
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
#include "../src/sleep.h"

static int fails;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }

/* HandOrDropItem (op 208 / 209) gives the player an item only with the player (a constant 0) as its holder */
static void test_hand_scan(void)
{
    static uint8_t b[0x80];
    memset(b, 0, sizeof b);
    /* 0x00: HandOrDropItem(tag3(0), reg0); RET   0x20: HandOrDropItem(tag3(4), reg0); RET   0x40: op 209 with "0" */
    put16(b + 0x00, 208); put16(b + 0x02, 2); put16(b + 0x04, 0x60); put16(b + 0x06, 0x66); put16(b + 0x08, 0xFFFF);
    put16(b + 0x20, 208); put16(b + 0x22, 2); put16(b + 0x24, 0x68); put16(b + 0x26, 0x66); put16(b + 0x28, 0xFFFF);
    put16(b + 0x40, 209); put16(b + 0x42, 2); put16(b + 0x44, 0x6E); put16(b + 0x46, 0x66); put16(b + 0x48, 0xFFFF);
    b[0x60] = 3; put32(b + 0x61, 0);          /* tag3(0) = actor(player) */
    b[0x66] = 0x07; b[0x67] = 0;              /* reg0, END */
    b[0x68] = 3; put32(b + 0x69, 4);          /* tag3(4) = Forte */
    b[0x6E] = 0x14; b[0x6F] = 0;              /* push 0, END */
    CHECK((scan_scene(b, sizeof b, 0) & SC_HAND) != 0, "hand scan: HandOrDropItem(player, item) is SC_HAND");
    CHECK((scan_scene(b, sizeof b, 0x20) & SC_HAND) == 0, "hand scan: HandOrDropItem(villager, item) is a prop, not SC_HAND");
    CHECK((scan_scene(b, sizeof b, 0x40) & SC_HAND) != 0, "hand scan: op 209 with a postfix 0 is SC_HAND");
    CHECK(expr_is_zero(b, sizeof b, 0x66) == 0, "hand scan: reg0 is not a constant");
    CHECK(expr_is_zero(b, 0x62, 0x60) == 0, "hand scan: a leaf past the bank's end is not read");
    CHECK((SC_HAND & SC_DONE) == 0 && (SC_HAND & (SC_OPS | SC_SUBEV | SC_FESTIVAL | SC_REWARD | SC_SPAWN | SC_FESRANK)) == 0,
          "hand scan: SC_HAND is its own bit");
}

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

/* one-shot game events (one_hook): a lost scene keeps its event, which is queued again later */
static int t_lose;   /* the fake original: its scene start was refused (or blocked by story_check_hook) */
static char __fastcall t_probe(void *ctx, const uint8_t *entry) { (void)ctx; (void)entry; if (t_lose) one_lost(EVK_STORY, -1); return 1; }
/* game event 28's handler reads and clears the scene context's follow-up state */
static uint32_t t_key28 = EVK_STORY;
static char __fastcall t_probe28(void *ctx, const uint8_t *entry)
{
    uint8_t *c = (uint8_t *)ctx;
    (void)entry;
    c[CTX_POST_FLAGS] &= (uint8_t)~0x40; c[CTX_POST_MODE] &= (uint8_t)~3; c[CTX_PREV_EVENT] = 0; c[CTX_PREV_EVENT + 1] = 0;
    if (t_lose) one_lost(t_key28, 1);
    return 1;
}

static uint8_t *t_img(void)
{
    uint8_t *img = (uint8_t *)calloc(1, 0xF00000);
    if (!img) return NULL;
    g_base = img;
    RF4V(void *, RVA_g_gameMainTask) = img;   /* a game is running (scene_idle) */
    return img;
}
static void t_img_free(uint8_t *img) { t_lose = 0; t_now = 0; g_base = NULL; free(img); }
static int t_kept(int kind) { int i, n = 0; for (i = 0; i < ONE_MAX; i++) n += s_one[i].used && s_one[i].kind == kind; return n; }

static void test_kind18(void)
{
    const uint64_t ev = 0x10012;   /* kind 18, byte 2 = 1 (type 57) */
    uint64_t q;
    uint8_t *img = t_img();
    if (!img) { CHECK(0, "kind18: no memory"); return; }
    s_oneOrig[0] = t_probe;
    t_now = 1000;
    memcpy(&q, &ev, 8);
    t_lose = 0;
    one_w0(NULL, (const uint8_t *)&q);
    CHECK(!t_kept(18), "kind18: a prompt that ran is not kept");
    t_lose = 1;
    one_w0(NULL, (const uint8_t *)&q);
    CHECK(t_kept(18) == 1 && s_one[0].ev == ev && s_one[0].key == EVK_STORY, "kind18: a refused prompt is kept (story token)");
    CHECK(!s_inOne && !s_oneLost, "kind18: the hook's flags are put back");
    one_w0(NULL, (const uint8_t *)&q);
    CHECK(t_kept(18) == 1, "kind18: the same event lost twice is kept once");
    tick_one();
    CHECK(RF4V(uint64_t, RVA_g_gameEventQueue) == 0, "kind18: not queued again before ONE_RETRY");
    t_now += ONE_RETRY;
    tick_one();
    CHECK(RF4V(uint64_t, RVA_g_gameEventQueue) == ev && !t_kept(18), "kind18: queued again at the queue head once idle");
    one_w0(NULL, (const uint8_t *)&q);   /* lost again: the first loss's time is kept */
    CHECK(t_kept(18) == 1 && s_one[0].tries == 1, "kind18: a second loss of the same prompt counts on");
    t_now += ONE_RETRY;
    tick_one();
    CHECK(t_kept(18) == 1, "kind18: not queued while the queue head is taken");
    RF4V(uint64_t, RVA_g_gameEventQueue) = 0;
    tick_one();
    CHECK(!t_kept(18) && s_one[0].tries == 2 && RF4V(uint64_t, RVA_g_gameEventQueue) == ev, "kind18: queued again once the head is free");
    RF4V(uint64_t, RVA_g_gameEventQueue) = 0;
    one_w0(NULL, (const uint8_t *)&q);
    t_now += ONE_AGE;
    tick_one();
    CHECK(!t_kept(18) && RF4V(uint64_t, RVA_g_gameEventQueue) == 0, "kind18: dropped when too old");
    one_w0(NULL, (const uint8_t *)&q);
    events_reset();
    CHECK(!t_kept(18), "kind18: a world reset drops it");
    t_img_free(img);
}

/* game event 28 (warp arrival): its context fields are kept and put back with the event; a room change drops it */
static void test_kind28(void)
{
    uint64_t q = 28;
    uint8_t *img = t_img(), *ctx;
    if (!img) { CHECK(0, "kind28: no memory"); return; }
    ctx = ctx_block();
    s_oneOrig[3] = t_probe28;
    t_now = 5000;
    RF4V(uint16_t, RVA_g_currentRoomId) = 64;
    ctx[CTX_POST_FLAGS] = 0x41; ctx[CTX_POST_MODE] = 0x82; put16(ctx + CTX_PREV_EVENT, 120);   /* story mode, warp event 120 */
    t_lose = 1;
    one_w3(ctx, (const uint8_t *)&q);
    CHECK(t_kept(28) == 1 && s_one[0].c66 == 120 && (s_one[0].c57 & 3) == 2 && (s_one[0].c56 & 0x40)
          && s_one[0].key == EVK_STORY && s_one[0].holder == 1, "kind28: kept with its follow-up state and key");
    CHECK(rd16(ctx + CTX_PREV_EVENT) == 0, "kind28: (the handler cleared the context)");
    t_now += ONE_RETRY;
    tick_one();
    CHECK(RF4V(uint64_t, RVA_g_gameEventQueue) == 28 && rd16(ctx + CTX_PREV_EVENT) == 120 && (ctx[CTX_POST_MODE] & 3) == 2
          && ctx[CTX_POST_MODE] == 0x82 && (ctx[CTX_POST_FLAGS] & 0x40), "kind28: queued again with its context put back");
    RF4V(uint64_t, RVA_g_gameEventQueue) = 0;
    put16(ctx + CTX_PREV_EVENT, 120);
    one_w3(ctx, (const uint8_t *)&q);
    RF4V(uint16_t, RVA_g_currentRoomId) = 65;
    t_now += ONE_RETRY;
    tick_one();
    CHECK(!t_kept(28) && RF4V(uint64_t, RVA_g_gameEventQueue) == 0, "kind28: dropped when this player left the room");
    t_key28 = EVK_SUBEV(60);   /* a town event's warp arrival: REG_SUBEV_NOW / _RSV read 0 here, the event is over */
    one_w3(ctx, (const uint8_t *)&q);
    CHECK(t_kept(28) == 1, "kind28: a town event's lost warp arrival is kept");
    t_now += ONE_RETRY;
    tick_one();
    CHECK(!t_kept(28) && RF4V(uint64_t, RVA_g_gameEventQueue) == 0, "kind28: dropped once its town event is over");
    t_key28 = EVK_STORY;
    events_reset();
    t_img_free(img);
}

/* a refused map setup scene: up to DEF_MAX wait at once, the oldest gives way, one id waits once */
static void test_defer_list(void)
{
    EvClass c;
    int i, n = 0;
    uint8_t *img = t_img();
    if (!img) { CHECK(0, "defer: no memory"); return; }
    memset(&c, 0, sizeof c);
    c.policy = POL_DEFER;
    for (i = 0; i < DEF_MAX + 1; i++) { t_now = 100 + (uint32_t)i; c.id = c.key = 0x20300000u + (uint32_t)i; defer_scene(&c); }
    for (i = 0; i < DEF_MAX; i++) n += s_def[i].on;
    CHECK(n == DEF_MAX, "defer: DEF_MAX scenes wait at once");
    for (i = 0; i < DEF_MAX; i++) CHECK(!s_def[i].on || s_def[i].c.id != 0x20300000u, "defer: the oldest gave way");
    defer_scene(&c);
    for (n = 0, i = 0; i < DEF_MAX; i++) n += s_def[i].on && s_def[i].c.id == c.id;
    CHECK(n == 1, "defer: the same scene waits once");
    def_drop(c.id);
    for (n = 0, i = 0; i < DEF_MAX; i++) n += s_def[i].on && s_def[i].c.id == c.id;
    CHECK(n == 0, "defer: a scene that starts no longer waits");
    c.policy = POL_REFUSE; c.id = 0x20400000u; defer_scene(&c);
    for (n = 0, i = 0; i < DEF_MAX; i++) n += s_def[i].on && s_def[i].c.id == c.id;
    CHECK(n == 0, "defer: only map setup scenes (types 6 / 15) wait");
    CHECK(DEFER_GIVEUP == 60 * 600, "defer: waits up to 10 min");
    events_reset();
    t_img_free(img);
}

/* town events belong to their starter (host table): its token's holder owns it; the others are refused,
 * except a scene whose trigger used an item up; the morning step runs on the owner */
static void test_chain(void)
{
    int h; uint32_t d;
    uint8_t *img = t_img();
    if (!img) { CHECK(0, "chain: no memory"); return; }
    events_reset();
    t_now = 2000;
    CHECK(host_acquire(2, EVK_SUBEV(60), 0x10200, 0, &h, &d) == 1, "chain: player 3 starts town event 60 (token granted)");
    CHECK(chain_starter(60) == 2, "chain: the token's holder is the starter");
    host_release(2, EVK_SUBEV(60));
    CHECK(chain_starter(60) == 2, "chain: ... also just after its release");
    t_now += CHAIN_RECENT;
    CHECK(chain_starter(60) == -1, "chain: an old release names nobody");
    chain_set(60, 2, "test");
    CHECK(s_chainView.bank == 60 && s_chainView.owner == 2, "chain: the host's own view follows its table");
    CHECK(host_acquire(1, EVK_SUBEV(60), 0, 0, &h, &d) == 0 && h == (2 | EV_HOLDER_CHAIN), "chain: another player's step is refused (owner, chain bit)");
    CHECK(holder_chain(h) && holder_player(h) == 2, "chain: the holder decodes");
    CHECK(host_acquire(2, EVK_SUBEV(60), 0, 0, &h, &d) == 1, "chain: the owner plays its steps");
    host_release(2, EVK_SUBEV(60));
    CHECK(host_acquire(1, EVK_SUBEV(60), 0, 1, &h, &d) == 1, "chain: a scene whose trigger used an item up is not refused by the owner");
    host_release(1, EVK_SUBEV(60));
    CHECK(host_acquire(1, EVK_SUBEV(61), 0, 0, &h, &d) == 1, "chain: other town events are free");
    host_release(1, EVK_SUBEV(61));
    CHECK(morning_runner(60) == 2 && morning_runner(61) == 0, "chain: the morning step runs on the owner, else the host");
    host_chain_release(1, "not the owner");
    CHECK(s_chain.owner == 2, "chain: only the owner gives it up");
    host_chain_release(2, "left");
    CHECK(s_chain.bank == 60 && s_chain.owner == -1 && s_chainView.owner == -1, "chain: given up (or left): no owner, the event stays");
    CHECK(host_acquire(1, EVK_SUBEV(60), 0, 0, &h, &d) == 1, "chain: then anyone plays its steps");
    host_release(1, EVK_SUBEV(60));
    CHECK(morning_runner(60) == 0, "chain: and the host runs its morning step");
    chain_set(60, 0, "host started it");
    CHECK(host_acquire(1, EVK_SUBEV(60), 0, 0, &h, &d) == 0 && holder_chain(h) && holder_player(h) == 0, "chain: the host's event refuses a guest");
    chain_set(0, -1, "over");
    CHECK(host_acquire(1, EVK_SUBEV(60), 0, 0, &h, &d) == 1, "chain: over: free");
    events_reset();
    t_img_free(img);
}

/* every-PC scenes pay once: the first copy that asks pays each op, again only after PAY_WINDOW */
static void test_pay_once(void)
{
    t_now = 10000;
    memset(s_paid, 0, sizeof s_paid);
    CHECK(host_pay_once(0x212C0ECE, 640) == 1, "pay: the first copy pays its prince points");
    CHECK(host_pay_once(0x212C0ECE, 640) == 0, "pay: the second copy does not");
    CHECK(host_pay_once(0x212C0ECE, 642) == 1, "pay: each op of the scene once");
    CHECK(host_pay_once(0x215B22FE, 640) == 1, "pay: another scene pays");
    t_now += PAY_WINDOW;
    CHECK(host_pay_once(0x212C0ECE, 640) == 1, "pay: after the window it pays again");
    memset(s_paid, 0, sizeof s_paid);
    t_now = 0;
}

/* scene sleeps (user decision 2026-10-21): every sleep waits for the others; only a bed may be left again */
static void test_sleep_rule(void)
{
    CHECK(sleep_hold_kind(1, 0, 1, 1) == SLEEP_WAIT_CANCEL, "sleep: a bed's cinematic sleep waits, cancel leaves");
    CHECK(sleep_hold_kind(0, 0, 1, 1) == SLEEP_WAIT_CANCEL, "sleep: a bed's quick sleep (bank 1120, argument 0) waits too, cancel leaves");
    CHECK(sleep_hold_kind(0, 0, 1, 0) == SLEEP_WAIT, "sleep: a scene's sleep (story / town event) waits for everyone, no cancel");
    CHECK(sleep_hold_kind(1, 0, 1, 0) == SLEEP_WAIT_CANCEL, "sleep: a cinematic sleep keeps its cancel");
    CHECK(sleep_hold_kind(0, 0, 0, 0) == SLEEP_RUN && sleep_hold_kind(1, 0, 0, 1) == SLEEP_RUN, "sleep: alone: at once");
    CHECK(sleep_hold_kind(1, 1, 1, 1) == SLEEP_RUN, "sleep: a sequence already started runs on");
    CHECK(sleep_scene_hides_others(1, 0), "bedwait: a scene here hides the other players");
    CHECK(!sleep_scene_hides_others(1, 1), "bedwait: waiting in a bed for the others does not hide them");
    CHECK(!sleep_scene_hides_others(0, 0) && !sleep_scene_hides_others(0, 1), "bedwait: no scene: nothing hidden");
    /* daybugs: the bed flags go down once the bed is left (a lone night left PF_IN_BED up: the host's next bed
     * counted that player as in bed and did not wait for anyone) */
    CHECK(!sleep_bed_idle(1, 0, 1000), "sleep: waiting in bed keeps the flag");
    CHECK(!sleep_bed_idle(0, 0, 5), "sleep: the bed sequence (op called every frame) keeps the flag");
    CHECK(!sleep_bed_idle(0, 1, 1000), "sleep: a scene held for the host's morning keeps the flag");
    CHECK(sleep_bed_idle(0, 0, SLEEP_IDLE_FRAMES + 1), "sleep: no bed op for half a second: the flags go down");
    /* daybugs: one night = one day. A guest whose bed began before the host's morning (night count 7) and reached
     * its night after it (count 8) has slept: its own night would move the morning clock to the next day */
    CHECK(sleep_night_passed(1, 1, 7, 8, 0), "sleep: the host's morning came while in bed: no second night");
    CHECK(!sleep_night_passed(1, 1, 7, 7, 0), "sleep: the morning has not come yet: the night runs");
    CHECK(!sleep_night_passed(1, 1, 7, 8, 1), "sleep: inside this PC's own night: nothing to skip");
    CHECK(!sleep_night_passed(1, 0, 7, 8, 0), "sleep: not in bed (a new bed arms with the current count)");
    CHECK(!sleep_night_passed(0, 1, 7, 8, 0), "sleep: the host's own nights are the world's");
}

/* a request's turn-in (op 525 / 458) is told from its offer (op 530); the active-request bit is g_npcQuestFlags +6 bit 1 */
static void test_request_scan(void)
{
    static uint8_t b[0x40];
    uint8_t *img;
    memset(b, 0, sizeof b);
    put16(b + 0x00, 458); put16(b + 0x02, 0); put16(b + 0x04, 525); put16(b + 0x06, 0); put16(b + 0x08, 0xFFFF);
    put16(b + 0x10, 530); put16(b + 0x12, 0); put16(b + 0x14, 0xFFFE); put16(b + 0x16, 0x00); put16(b + 0x18, 0xFFFF);
    CHECK((scan_scene(b, sizeof b, 0) & (SC_QDONE | SC_QACCEPT)) == SC_QDONE, "request scan: ShowQuestReward + CompleteQuest = a turn-in");
    CHECK((scan_scene(b, sizeof b, 0x10) & (SC_QDONE | SC_QACCEPT)) == (SC_QDONE | SC_QACCEPT), "request scan: an offer that can also turn in is not one");
    if (!(img = t_img())) { CHECK(0, "request: no memory"); return; }
    CHECK(!request_active(), "request: bit clear = no active request");
    img[RVA_g_npcQuestFlags + 6] = 0x02;
    CHECK(request_active(), "request: +0xE9AC6A bit 0x02 = the request is active");
    t_img_free(img);
}

static void test_req_busy(void)
{
    memset(&s_req, 0, sizeof s_req);
    CHECK(!req_busy(EVK_STORY), "req: idle");
    s_req.state = RQ_WAIT; s_req.key = EVK_SUBEV(60);
    CHECK(req_busy(EVK_STORY) && !req_busy(EVK_SUBEV(60)), "req: another key's request in flight blocks, its own does not");
    s_req.state = RQ_DONE;
    CHECK(req_busy(EVK_STORY), "req: another key's answer not picked up yet blocks");
    memset(&s_req, 0, sizeof s_req);
}

int main(void)
{
    test_kind18();
    test_kind28();
    test_defer_list();
    test_chain();
    test_pay_once();
    test_sleep_rule();
    test_req_busy();
    test_hand_scan();
    test_request_scan();
    test_scan();
    test_leave_scan();
    test_leave_diff();
    test_judged();
    test_day_key();
    if (fails) { printf("events_test: %d FAILED\n", fails); return 1; }
    printf("events_test: ALL OK\n");
    return 0;
}
