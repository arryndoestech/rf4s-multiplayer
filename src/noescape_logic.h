/* noescape_logic.h - noescape: the rule of the "Disable Escape" session value (DESIGN.md section 14,
 * Disable Escape), shared by noescape.c and tests/noescape_test.c. No game memory is read here.
 *
 * The host picks one of three values (options.c OPTV_NO_ESCAPE, rf4mp.ini [options] no_escape); every PC
 * enforces it for its own player with the host's value: Off = the game decides as always, Boss battles =
 * refused while a boss fight runs in this player's room, Always = refused everywhere. Only while the
 * world is shared (a session with other players in it); alone the game decides. */
#pragma once

enum { NE_OFF, NE_BOSS, NE_ALWAYS, NE_COUNT };

static __inline int ne_clamp(int v) { return v < NE_OFF || v >= NE_COUNT ? NE_OFF : v; }

/* the panel's names of the three values */
static __inline const char *ne_value_name(int v)
{
    static const char *const n[NE_COUNT] = { "Off", "Boss battles", "Always" };
    return n[ne_clamp(v)];
}

/* refuse this Escape? mode = the host's value, session = others share this world, own_player = the
 * caster is this PC's player (not a companion or a villager), boss_fight = a boss fight runs in this
 * player's room (noescape.c: monsters_boss_active). 0 = let the game decide, else the value that refused */
static __inline int ne_refuse(int mode, int session, int own_player, int boss_fight)
{
    mode = ne_clamp(mode);
    if (mode == NE_OFF || !session || !own_player) return 0;
    if (mode == NE_ALWAYS) return NE_ALWAYS;
    return boss_fight ? NE_BOSS : 0;
}

/* the toast that explains the game's refusal sound */
static __inline const char *ne_toast(int refused)
{
    return refused == NE_ALWAYS ? "Escape is disabled by the host"
                                : "Escape is disabled by the host during boss battles";
}

/* one toast per press, not one per frame of a held button: a new toast only NE_TOAST_GAP_MS after the last */
#define NE_TOAST_GAP_MS 2000u
static __inline int ne_toast_due(unsigned now_ms, unsigned last_ms, int ever)
{
    return !ever || now_ms - last_ms >= NE_TOAST_GAP_MS;
}
