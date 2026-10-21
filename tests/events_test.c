/* Offline checks of events.c's pure pieces (the festival days, DESIGN.md section 13): the scene scan's op flags,
 * the judged-contest "results still due" rule and the game-day key. events.c is compiled in with stubs for
 * the mod functions it calls; nothing here touches a game. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

uint8_t *g_base;
void mp_log(const char *fmt, ...) { (void)fmt; }
int hook_call(uint32_t a, uint32_t b, void *c) { (void)a; (void)b; (void)c; return 0; }
int patch_bytes(uint32_t a, const uint8_t *e, const uint8_t *w, int n, const char *what) { (void)a; (void)e; (void)w; (void)n; (void)what; return 0; }
uint32_t mp_tick(void) { return 0; }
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
    CHECK(scan_scene(b, sizeof b, 0) == (SC_FESRANK | SC_REWARD), "scan: op 569 behind a CALL is SC_FESRANK (and 462 SC_REWARD)");
    CHECK(scan_scene(b, sizeof b, 0x30) == SC_FESTIVAL, "scan: op 559 alone is SC_FESTIVAL");
    CHECK((SC_FESRANK & (SC_SUBEV | SC_FESTIVAL | SC_REWARD | SC_SPAWN | SC_DONE)) == 0, "scan: SC_FESRANK is its own bit");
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

int main(void)
{
    test_scan();
    test_judged();
    test_day_key();
    if (fails) { printf("events_test: %d FAILED\n", fails); return 1; }
    printf("events_test: ALL OK\n");
    return 0;
}
