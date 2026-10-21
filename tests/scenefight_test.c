/* The v9 scene-fight and seal-door rules (src/scenefight.h, DESIGN.md section 10): which scene
 * monsters are shared from which side, when a paused authority keeps its place, when it grants a
 * mirror's MK_WANT, and when a mirror holds its doors shut. Also the v9 wire layouts, and (v11) the
 * event-actor stream's rules and wire layout (src/sceneactors.h, "Event actors for everyone").
 * Build + run: cmd //c "C:\abs\path\tests\build_tests.bat" */
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include "monsters.h"
#include "scenefight.h"
#include "sceneactors.h"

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

    /* barrierkeep: a fainted authority hands its room over before the warp */
    CHECK(sf_leaving(1, 0, 1, 0), "fainted in the field, the fade started: leaving");
    CHECK(!sf_leaving(1, 0, 0, 0), "down, the fade not started yet: not yet");
    CHECK(!sf_leaving(1, 0x2, 1, 0) && !sf_leaving(1, 0x1000, 1, 0), "game states 0x401002: knocked down and up again, no warp");
    CHECK(sf_leaving(0, 0, 0, 1), "the death sequence (warp) runs: leaving");
    CHECK(!sf_leaving(0, 0, 1, 0), "another state tick: not fainted");
    CHECK(sf_leave_handoff(1, 1, 1, 0), "the authority (player 0) fainted, player 1 stays: handed to 1");
    CHECK(!sf_leave_handoff(1, 1, 0, 0) && !sf_leave_handoff(1, 1, -1, 0), "alone on the place: nothing to hand over");
    CHECK(!sf_leave_handoff(0, 1, 1, 0), "a mirror has nothing to hand over");
    CHECK(!sf_leave_handoff(1, 0, 1, 0), "alive: kept");
    /* the hold now also covers a running scene that spawns (sf_pause_hold's second argument) */
    CHECK(!sf_pause_handoff(1, 500, 120, 1, sf_pause_hold(1, 0 || 1)), "trap chest's ambush scene runs: kept");

    /* barrierkeep: a mirror's own scene fight that no stream took (the Water Ruins trap chest) */
    CHECK(sf_orphan_want(4, 0, 60, 30), "four own Minotaurs, none bound, settled, its scene over: ask");
    CHECK(!sf_orphan_want(4, 0, 59, 30), "too young");
    CHECK(!sf_orphan_want(4, 0, 600, 29), "its scene just ended (copies bind in that time)");
    CHECK(!sf_orphan_want(1, 3, 600, 600), "the map scene ran on every PC (copies bound): never asks");
    CHECK(!sf_orphan_want(0, 0, 600, 600), "no own scene monster");

    /* v9 wire */
    CHECK(MON_VER >= 10, "MON_VER %d", MON_VER);
    CHECK(MK_WANT == 16, "MK_WANT %d", (int)MK_WANT);
    CHECK(sizeof(MonPresence) == 8, "MonPresence %d bytes", (int)sizeof(MonPresence));
    CHECK(offsetof(MonPresence, busy) == 3, "MonPresence.busy at %d", (int)offsetof(MonPresence, busy));
    CHECK(sizeof(MonHandoff) == 8, "MonHandoff %d bytes", (int)sizeof(MonHandoff));
    CHECK((MHOF_ASKED & (MPF_PAUSED | MPF_AWAY | MPF_AUTH | MPF_SPAWNED | MPF_BOSS | MPF_BOSSDONE)) == 0, "MHOF_ASKED is a free bit");

    /* ---------------- v11: event actors for everyone (sceneactors.h) */
    CHECK(MON_VER == 11 && MK_EACTORS == 17, "v11 wire: MON_VER %d, MK_EACTORS %d", MON_VER, (int)MK_EACTORS);
    CHECK(sizeof(EaState) == 44 && sizeof(EaHdr) == 8, "EaState %d, EaHdr %d", (int)sizeof(EaState), (int)sizeof(EaHdr));
    CHECK(offsetof(EaState, x) == 8 && offsetof(EaState, anim_time) == 32 && offsetof(EaState, scale) == 40, "EaState layout");
    CHECK(sizeof(MonMsgHdr) + sizeof(EaHdr) + EA_PER_MSG * sizeof(EaState) <= 1188, "a full message fits NET_MAX_UNREL");
    CHECK(EA_PER_MSG <= 255, "count fits MonMsgHdr.count");
    /* chars a copy can be made of (Actor_SpawnAtPos's branches) */
    CHECK(ea_char_ok(27) && ea_char_ok(41) && ea_char_ok(1), "villager chars as event actors (Traveler 27, Soldier 41)");
    CHECK(ea_char_ok(309) && ea_char_ok(269) && ea_char_ok(272) && ea_char_ok(348), "char_event actors (Pico, Search, Save Point)");
    CHECK(ea_char_ok(149) && ea_char_ok(235) && ea_char_ok(376), "monster-range figures (Soldier 149, Ventuswill 235, 376)");
    CHECK(!ea_char_ok(0) && !ea_char_ok(349) && !ea_char_ok(358) && !ea_char_ok(392), "player, companion-type specials, unknown");
    CHECK(ea_copy_char_ok(235) && !ea_copy_char_ok(240) && !ea_copy_char_ok(242) && !ea_copy_char_ok(245) && !ea_copy_char_ok(225)
          && !ea_copy_char_ok(298) && ea_copy_char_ok(296) && ea_copy_char_ok(300), "chars whose spawn starts effects / actions: no copy");
    CHECK(!ea_stream_ok(240, 4 | 0x800, 0x80, 1, 500, 0, 0, 1), "not even under script control");
    /* what a PC streams */
    CHECK(ea_stream_ok(309, 108, 0, 1, 100, 0, 0, 1), "Pico (char_event) is streamed");
    CHECK(ea_stream_ok(27, 10, 0, 1, 100, 0, 0, 1), "a Traveler figure (char_npc) is streamed");
    CHECK(!ea_stream_ok(56, 4, 0, 1, 500, 0, 0, 1), "a live Minotaur not under script control is a fight: scene-fight rules");
    CHECK(!ea_stream_ok(228, 4 | 0x800, 0, 1, 500, 0, 0, 1), "a live boss in its fight: the boss path");
    CHECK(ea_stream_ok(235, 4 | 0x800, 0x80, 1, 500, 0, 0, 1), "Ventuswill under script control (a cutscene figure)");
    CHECK(ea_stream_ok(56, 4 | 2, 0, 1, 500, 0, 0, 1), "op 181 made it a talkable prop: streamed");
    CHECK(ea_stream_ok(149, 4, 0x80, 1, 500, 0, 0, 1), "a scripted soldier (op 173): streamed");
    CHECK(!ea_stream_ok(149, 4, 0x80, 1, 0, 0, 0, 1), "a dead monster-range actor: not shown");
    CHECK(ea_stream_ok(142, 4, 0, 1, 0, 0, 0, 1), "a chest prop (141..143 is no fight)");
    CHECK(!ea_stream_ok(149, 4, 0x80, 1, 500, 1, 0, 1), "monsters.c streams / mirrors it: left out");
    CHECK(!ea_stream_ok(309, 108, 0, 1, 100, 0, 1, 1), "marked for destruction / fading");
    CHECK(!ea_stream_ok(309, 108, 0, 1, 100, 0, 0, 0), "no scene node: nothing to see");
    CHECK(!ea_stream_ok(27, 0x200, 0, 1, 100, 0, 0, 1) && !ea_stream_ok(27, 1, 0, 1, 100, 0, 0, 1), "companion / player class");
    CHECK(ea_stream_ok(309, 108, 0, 0, 0, 0, 0, 1), "no stats: streamed");
    /* change detection and rate */
    {
        EaState a, b;
        memset(&a, 0, sizeof a); a.key = 100; a.char_id = 309; a.x = 4096 * 50; a.anim = 14763; a.anim_time = 3.0f;
        b = a; b.anim_time = 9.0f;
        CHECK(!ea_changed(&a, &b), "the clip time alone is no change (keepalives carry it)");
        b = a; b.x += 1; CHECK(ea_changed(&a, &b), "position");
        b = a; b.flags ^= EAF_HIDDEN; CHECK(ea_changed(&a, &b), "hidden");
        b = a; b.anim = 14764; CHECK(ea_changed(&a, &b), "a new clip");
        b = a; b.scale = 8192; CHECK(ea_changed(&a, &b), "scale (op 176)");
        b = a; b.alpha = 128; CHECK(ea_changed(&a, &b), "alpha (op 171)");
        b = a; b.facing = 0x4000; CHECK(ea_changed(&a, &b), "facing (op 163)");
    }
    CHECK(ea_send_due(1, 2) && !ea_send_due(1, 1), "a change goes out every 2 ticks");
    CHECK(!ea_send_due(0, 14) && ea_send_due(0, 15), "keepalive every 15 ticks: a late joiner has the set within 15");
    /* sources: no flicker between two PCs that both stream the same actor */
    CHECK(ea_take_source(-1, 0, 2), "no copy yet: take it");
    CHECK(ea_take_source(1, 1, 1), "the same source");
    CHECK(!ea_take_source(1, 1, 0) && !ea_take_source(0, 1, 2), "a fresh source is kept, whatever the index");
    CHECK(ea_take_source(1, 0, 2), "a stale source gives way");
    /* spawning and removal */
    CHECK(ea_spawn_ok(0, 1, 0), "shown");
    CHECK(!ea_spawn_ok(1, 1, 0), "never a second copy: this PC's own scene has the key and char");
    CHECK(!ea_spawn_ok(0, 0, 0), "not before settling on the place (its own map-enter scene first)");
    CHECK(!ea_spawn_ok(0, 1, 1), "not during this PC's own scene");
    CHECK(ea_full_drops(1, 0) && !ea_full_drops(1, 1) && !ea_full_drops(0, 0), "a whole set without it removes it; a split set does not");
    /* playback clock */
    {
        double p = ea_play_step(0, 0, 1000);
        CHECK(p == 1000 - EA_DELAY, "starts EA_DELAY behind (%f)", p);
        p = ea_play_step(p, 1, 1002);
        CHECK(p > 994.0 && p <= 1002.0, "advances towards newest - delay (%f)", p);
        CHECK(ea_play_step(5000, 1, 1000) == 1000 - EA_DELAY, "far off: snaps");
        CHECK(ea_play_step(999.5, 1, 1000) <= 1000.0, "never ahead of the newest state");
    }
    /* sampling */
    {
        EaRingEnt r[EA_RING];
        EaState o;
        uint32_t sa = 0;
        int br = 0;
        memset(r, 0, sizeof r);
        CHECK(!ea_sample(r, EA_RING, 100, &o, &sa, &br), "no state");
        r[0].have = 1; r[0].stamp = 100; r[0].s.x = 0; r[0].s.y = 0; r[0].s.facing = 0xFF00; r[0].s.anim = 5; r[0].s.anim_time = 1.0f;
        r[1].have = 1; r[1].stamp = 110; r[1].s.x = 4096 * 10; r[1].s.y = 4096 * 20; r[1].s.facing = 0x0100; r[1].s.anim = 5; r[1].s.anim_time = 11.0f;
        CHECK(ea_sample(r, EA_RING, 105, &o, &sa, &br) && sa == 100 && br, "bracketed");
        CHECK(o.x == 4096 * 5 && o.y == 4096 * 10, "halfway position (%d, %d)", o.x, o.y);
        CHECK(o.facing == 0, "facing wraps the short way (%04X)", o.facing);
        CHECK(o.anim_time > 5.9f && o.anim_time < 6.1f, "clip time interpolated (%f)", o.anim_time);
        CHECK(ea_sample(r, EA_RING, 120, &o, &sa, &br) && sa == 110 && !br && o.x == 4096 * 10, "after the newest: held");
        CHECK(ea_sample(r, EA_RING, 50, &o, &sa, &br) && sa == 100 && o.x == 0, "before the oldest: the oldest");
        r[1].s.x = 4096 * 200; r[1].s.anim = 6; r[1].s.anim_time = 0.5f;
        CHECK(ea_sample(r, EA_RING, 108, &o, &sa, &br) && o.x == 0, "a jump of 64 units or more is not blended");
        CHECK(o.anim == 6 && o.anim_time == 0.5f, "a new clip from B once halfway, with its own time");
        CHECK(ea_sample(r, EA_RING, 102, &o, &sa, &br) && o.anim == 5 && o.anim_time == 1.0f, "before halfway: A's clip");
    }

    if (g_fail) { printf("scenefight_test: %d failure(s)\n", g_fail); return 1; }
    printf("scenefight_test: all checks passed\n");
    return 0;
}
