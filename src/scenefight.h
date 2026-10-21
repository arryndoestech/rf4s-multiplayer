/* scenefight.h: the pure decisions behind the v9 scene-fight and seal-door rules (DESIGN.md section 10,
 * "Scene-spawned monsters" and "Seal doors on a mirror"), shared by monsters.c / monspawn.c and
 * tests/scenefight_test.c. No game memory is read here. */
#pragma once
#include <stdint.h>

/* the class of a scene (scene VM state, bank slot kind +8, bank index +0xC of MycfBankSlot_t) */
enum { SF_SC_MAP = 0,     /* no scene, or a map / global bank scene: every PC runs its own copy */
       SF_SC_ONE = 1,     /* primary bank 48..224 (town event, quest/request, story): one PC runs it (events.c) */
       SF_SC_TALK = 2 };  /* another primary bank (villager talk banks): per PC, never shared */

static __inline int sf_scene_class(uint32_t vmState, int bankKind, int32_t bank)
{
    if (vmState < 2 || vmState > 4 || bankKind != 1) return SF_SC_MAP;
    return (bank >= 48 && bank <= 224) ? SF_SC_ONE : SF_SC_TALK;
}

/* the class a scene monster gets when it appears at frame `now`: the class of a scene that ran within
 * the last 2 frames (the spawn op runs inside the task chain, after monspawn_tick); a villager-bank
 * scene wins over a one-PC scene (never shared) */
static __inline int sf_appear_class(uint32_t now, uint32_t lastOne, uint32_t lastTalk)
{
    if (now - lastTalk <= 2) return SF_SC_TALK;
    if (now - lastOne <= 2) return SF_SC_ONE;
    return SF_SC_MAP;
}

/* may a scene monster of class cls be shared from this side? auth 1: the authority puts it into the
 * kill list and streams it; auth 0: a mirror binds it in place to a streamed MSF_EVENT state (only map
 * scenes run on every PC, so only their copies have a counterpart) */
static __inline int sf_share_class(int cls, int auth)
{
    return cls == SF_SC_MAP || (auth && cls == SF_SC_ONE);
}

/* MonPresence.busy from the authority's gate_mng countdown (+100) and its room-clear count */
static __inline uint8_t sf_busy_byte(uint32_t countdown, int count)
{
    if (countdown) return 255;
    if (count < 0) return 0;
    return (uint8_t)(count > 254 ? 254 : count);
}

/* a mirror holds its gate_mng countdown up (the doors and the room-clear check then see 0xFFFF, "not
 * clear") while its own count is 0 but the authority's is not: its door then opens when the
 * authority's room is clear, not when the mirrored monsters are gone while a gate still stands there.
 * With a local count above 0 the game's own count already keeps the door shut (and a held countdown
 * would keep an open door from closing). */
static __inline int sf_door_hold(int isMirror, int authFresh, uint8_t authBusy, int localCount)
{
    return isMirror && authFresh && authBusy != 0 && localCount == 0;
}

/* a paused authority hands its place over (pause handoff) unless it is held (sceneHold, sf_pause_hold):
 * that scene's monsters would become another PC's while the scene still drives them (Yokmir Forest's
 * first visit, 2026-10-21) */
static __inline int sf_pause_handoff(int away, uint32_t sinceRole, uint32_t hold, int successorOk, int sceneHold)
{
    return away && sinceRole >= hold && successorOk && !sceneHold;
}

/* v10 (user decisions 2026-10-21: "fights during a cutscene: the others keep fighting"; monsters keep
 * moving while the authority sits in the quick tool menu): a pause holds the place only while this PC's
 * scene runs (localScene: mp_local_scene(0), not a plain villager talk) AND a fight its one-PC scene
 * spawned lives here (sceneFight: monspawn_scene_fight(0)). Any other scene, a menu, or a story boss
 * fight after its intro hands the place over; this PC asks for it back with MK_WANT (sf_want_send). */
static __inline int sf_pause_hold(int localScene, int sceneFight)
{
    return localScene && sceneFight;
}

/* v10: a mirror whose one-PC scene's fight lives here asks for the place (MK_WANT) while its scene runs or
 * once it plays again, not while it sits in a menu (away without a scene): a grant then would be handed
 * straight back by the pause handoff, every HANDOFF_HOLD ticks */
static __inline int sf_want_send(int away, int localScene)
{
    return !away || localScene;
}

/* the authority answers a mirror's MK_WANT with a handoff unless its own scene or one-PC fight holds
 * the place, or another authority is yielding to it right now */
static __inline int sf_grant_want(int isAuth, int askerOnPlace, int sceneHold, int yielding)
{
    return isAuth && askerOnPlace && !sceneHold && !yielding;
}
