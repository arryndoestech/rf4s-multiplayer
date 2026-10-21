/* The v9 scene-fight and seal-door rules (src/scenefight.h, DESIGN.md section 10): which scene
 * monsters are shared from which side, when a paused authority keeps its place, when it grants a
 * mirror's MK_WANT, and when a mirror holds its doors shut. Also the v9 wire layouts.
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <stddef.h>
#include "monsters.h"
#include "scenefight.h"

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    /* scene classes: the bank ranges of events.c (48..210 town events / quests, 211..224 story) */
    CHECK(sf_scene_class(4, 1, 212) == SF_SC_ONE, "story bank 212 (Yokmir Forest, chapter 41) is one PC's");
    CHECK(sf_scene_class(3, 1, 48) == SF_SC_ONE && sf_scene_class(2, 1, 224) == SF_SC_ONE, "48 and 224 are one PC's");
    CHECK(sf_scene_class(4, 1, 47) == SF_SC_TALK && sf_scene_class(4, 1, 225) == SF_SC_TALK, "villager banks");
    CHECK(sf_scene_class(4, 1, 3) == SF_SC_TALK, "Volkanon's bank 3 (festival talk) stays per PC");
    CHECK(sf_scene_class(4, 2, 212) == SF_SC_MAP && sf_scene_class(4, 0, 0) == SF_SC_MAP, "map / global banks");
    CHECK(sf_scene_class(1, 1, 212) == SF_SC_MAP && sf_scene_class(5, 1, 212) == SF_SC_MAP, "VM idle or done");

    /* appearance window: 2 frames after the scene's frame, a villager scene wins */
    CHECK(sf_appear_class(100, 98, 0x80000000u) == SF_SC_ONE, "spawned 2 frames after the story frame");
    CHECK(sf_appear_class(100, 97, 0x80000000u) == SF_SC_MAP, "3 frames later it is a map monster");
    CHECK(sf_appear_class(100, 100, 99) == SF_SC_TALK, "both ran: never shared");
    CHECK(sf_appear_class(5, 0x80000000u, 0x80000000u) == SF_SC_MAP, "no scene since boot");

    /* sharing sides */
    CHECK(sf_share_class(SF_SC_MAP, 0) && sf_share_class(SF_SC_MAP, 1), "map-scene monsters both ways");
    CHECK(sf_share_class(SF_SC_ONE, 1) && !sf_share_class(SF_SC_ONE, 0), "one-PC scene monsters: from the authority only");
    CHECK(!sf_share_class(SF_SC_TALK, 1) && !sf_share_class(SF_SC_TALK, 0), "villager-bank monsters never");

    /* pause handoff: away, held long enough, a successor, and no scene / fight here */
    CHECK(sf_pause_handoff(1, 120, 120, 1, 0), "a paused authority hands off");
    CHECK(!sf_pause_handoff(1, 359, 120, 1, 1), "not during its story scene (the 2026-10-21 Yokmir log: 359 ticks)");
    CHECK(!sf_pause_handoff(1, 119, 120, 1, 0) && !sf_pause_handoff(0, 500, 120, 1, 0) && !sf_pause_handoff(1, 500, 120, 0, 0),
          "too soon, not away, or no settled successor");
    /* v10: what holds a paused authority's place */
    CHECK(sf_pause_hold(1, 1), "its one-PC scene runs and that scene's fight lives (Yokmir's orc): kept");
    CHECK(!sf_pause_hold(1, 0), "a cutscene without its own fight: the others keep fighting");
    CHECK(!sf_pause_hold(0, 1), "the quick tool menu during a story boss fight (no scene): handed over");
    CHECK(!sf_pause_hold(0, 0), "a menu during a field fight: handed over");
    CHECK(sf_pause_handoff(1, 120, 120, 1, sf_pause_hold(0, 1)), "Ambrosia keeps moving while its player is in a menu");
    /* v10: MK_WANT from a mirror whose scene's fight lives here */
    CHECK(sf_want_send(0, 0), "playing again: asks for the place back");
    CHECK(!sf_want_send(1, 0), "still in the menu: does not ask (no ping-pong)");
    CHECK(sf_want_send(1, 1), "in its scene: asks at once (the v9 rule)");

    /* MK_WANT */
    CHECK(sf_grant_want(1, 1, 0, 0), "granted");
    CHECK(!sf_grant_want(0, 1, 0, 0), "only the authority grants");
    CHECK(!sf_grant_want(1, 0, 0, 0), "the asker must be on the place");
    CHECK(!sf_grant_want(1, 1, 1, 0), "kept while the authority's own scene or fight runs");
    CHECK(!sf_grant_want(1, 1, 0, 1), "not while yielding");

    /* door count byte and the mirror's hold */
    CHECK(sf_busy_byte(0, 0) == 0 && sf_busy_byte(0, 1) == 1 && sf_busy_byte(0, 300) == 254, "count clipped to 254");
    CHECK(sf_busy_byte(30, 0) == 255 && sf_busy_byte(1, 5) == 255, "countdown running: not countable");
    CHECK(sf_busy_byte(0, -1) == 0, "negative count");
    CHECK(sf_door_hold(1, 1, 1, 0), "the authority's gate still stands, nothing here: hold");
    CHECK(!sf_door_hold(1, 1, 1, 2), "own monsters keep the door shut already (and let it close)");
    CHECK(!sf_door_hold(1, 1, 0, 0), "the authority's room is clear: open");
    CHECK(!sf_door_hold(1, 0, 3, 0), "no fresh authority presence: the local count decides");
    CHECK(!sf_door_hold(0, 1, 3, 0), "only mirrors hold");
    CHECK(sf_door_hold(1, 1, 255, 0), "the authority's countdown still runs: hold");

    /* v9 wire */
    CHECK(MON_VER == 10, "MON_VER %d", MON_VER);
    CHECK(MK_WANT == 16, "MK_WANT %d", (int)MK_WANT);
    CHECK(sizeof(MonPresence) == 8, "MonPresence %d bytes", (int)sizeof(MonPresence));
    CHECK(offsetof(MonPresence, busy) == 3, "MonPresence.busy at %d", (int)offsetof(MonPresence, busy));
    CHECK(sizeof(MonHandoff) == 8, "MonHandoff %d bytes", (int)sizeof(MonHandoff));
    CHECK((MHOF_ASKED & (MPF_PAUSED | MPF_AWAY | MPF_AUTH | MPF_SPAWNED | MPF_BOSS | MPF_BOSSDONE)) == 0, "MHOF_ASKED is a free bit");

    if (g_fail) { printf("scenefight_test: %d failure(s)\n", g_fail); return 1; }
    printf("scenefight_test: all checks passed\n");
    return 0;
}
