/* wobj_logic.h - the pure decisions behind the shared puzzle switches (world.c, DESIGN.md section 5
 * "Puzzle switches") and the barn's produce claims and stream source (barnsync.c, section 8b). No
 * game memory is touched here, so tests/worldobj_test.c runs them offline. */
#pragma once
#include <stdint.h>

#define WO_TOUCH_MAX    12     /* hold-down switches one player stands on at once (ids per message) */
#define WO_TOUCH_STALE  90     /* frames: a touch set nobody refreshed (sent every 30 while held) is dropped */

/* Another player's hold-down switches: the zone-2 flag ids of the ones it stands on, on its place. */
typedef struct {
    uint16_t room;
    uint32_t place;
    uint32_t rx;               /* this PC's mp_tick() when the set arrived */
    int      n;
    int16_t  ids[WO_TOUCH_MAX];
} WoTouchSet;

static __inline int wo_has(const int16_t *ids, int n, int16_t f)
{
    int i;
    for (i = 0; i < n; i++) if (ids[i] == f) return 1;
    return 0;
}

/* Adds f once; 0 when the set is full. */
static __inline int wo_add(int16_t *ids, int *n, int16_t f)
{
    if (wo_has(ids, *n, f)) return 1;
    if (*n >= WO_TOUCH_MAX) return 0;
    ids[(*n)++] = f;
    return 1;
}

/* The same flags, in any order. */
static __inline int wo_set_equal(const int16_t *a, int na, const int16_t *b, int nb)
{
    int i;
    if (na != nb) return 0;
    for (i = 0; i < na; i++) if (!wo_has(b, nb, a[i])) return 0;
    return 1;
}

/* The player of set s stands on a switch of flag f on this PC's place right now. */
static __inline int wo_touch_counts(const WoTouchSet *s, uint16_t room, uint32_t place, uint32_t now, int16_t f)
{
    return s->n > 0 && now - s->rx < WO_TOUCH_STALE && s->room == room && s->place == place && wo_has(s->ids, s->n, f);
}

/* The sprite frame a flag switch shows (Object_TickInteractiveFlagSyncAndScriptTrigger +0x14CE30 and
 * the two inits): a hold-down switch is down (1) while someone stands on it; one that stays down shows
 * its pressed state, which is the flag set for type 46 (mode 0) and the flag clear for type 63 (mode 1). */
static __inline int wo_switch_frame(int hold, int mode, int touched, int flagSet)
{
    if (hold) return touched ? 1 : 0;
    return (mode ? !flagSet : flagSet) ? 1 : 0;
}

/* ---- barn produce (MonsterFarm_TickDailyProduceDrop +0x1E2500) ---- */
#define WO_FARM_COLLECTED  0x1u      /* g_MonsterFarmTable record +32: produce rolled today */
#define WO_FARM_OWNED      0x1000u   /* the record is occupied (FarmMonsterMng_Tick tests it before the roll) */

/* Host: may a guest roll record's produce today? Only for the host's current day (its daily seed), an
 * occupied record whose produce nobody rolled yet, and no produce item of today still standing in the
 * host's manager slot. */
static __inline int wo_produce_grant(uint32_t recFlags, int slotBusy, uint32_t seedAsked, uint32_t seedNow)
{
    return seedAsked == seedNow && (recFlags & WO_FARM_OWNED) && !(recFlags & WO_FARM_COLLECTED) && !slotBusy;
}

/* ---- barn stream source ---- */
/* A follower (player index me) takes the barn stream of the lowest player index below its own that is
 * on its place: the host when it is there, else the lowest guest (the map authority, mp_map_authority).
 * cur = the source it follows now (-1 none), curFresh = that source sent recently. */
static __inline int wo_take_source(int from, int me, int cur, int curFresh)
{
    if (from < 0 || from >= me) return 0;
    if (cur < 0 || !curFresh) return 1;
    return from <= cur;
}
