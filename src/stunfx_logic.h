/* stunfx_logic.h - the pure bookkeeping behind the dizzy stars over other players' puppets and companion
 * puppets (puppet.c "dizzy stars", DESIGN.md section 7 "Dizzy"). The game's dizzy state: a hit whose stun
 * value (attack +334) fills the target's stats +168 meter past 100 sets actor +0xB4 bit 0x100
 * (Combat_GetStatusProcMask +0x961B0); the hurt or knockdown tick then calls the dizzy begin (+0xA9DF0,
 * misnamed Actor_BeginFallIntoPitDeath in the IDB), which installs the dizzy tick (+0xA9F60, misnamed
 * Actor_TickFallingDeathAnim) for 240 frames, plays SE_PIYORI and fires action 24 twice (the yellow chicks,
 * archive 2220 piyo, ActionConstructor_OrbitAroundParentVFX +0xBF9E0). Each chick's tick
 * (ActionTask_TickOrbitAroundParent +0xBFAB0) circles its parent while the parent's task tick is the dizzy
 * tick, and fades out and ends once it is not.
 *
 * A puppet's tick is never the dizzy tick, so the receiver keeps, per shown actor, whether the sender says
 * it is dizzy (and shown), and per chick it spawned, which actor and which dizzy spell ("gen") it belongs
 * to. A chick keeps circling while its actor's entry is still on, of the same gen, and was refreshed this
 * tick or the one before; otherwise it fades out as the game's do. No game memory is touched here, so
 * tests/stunfx_test.c runs it offline. */
#pragma once
#include <stdint.h>
#include <string.h>

#define DZ_ACTORS       16        /* actors shown at once: 3 players' bodies + their companion puppets, with room */
#define DZ_STARS        32        /* chicks alive at once (2 per dizzy spell, plus fading ones) */
#define DZ_FRESH        2         /* ticks an entry stays valid without a refresh (its module stopped showing it) */

#define DZ_SPAWN        1         /* dz_set: spawn the chicks now */
#define DZ_SOUND        2         /* dz_set: and play the dizzy sound (the sender's flag itself just came on) */

typedef struct {
    const void *actor;            /* NULL = free */
    uint8_t  flag;                /* the sender's dizzy flag at the last refresh */
    uint8_t  on;                  /* flag and shown (not hidden) at the last refresh: chicks wanted */
    uint8_t  gen;                 /* +1 at every spawn */
    uint32_t seen;                /* tick of the last refresh */
} DzActor;

typedef struct {
    const void *task;             /* the chick's work buffer (what its tick is called with); NULL = free */
    const void *actor;            /* the actor it circles */
    uint8_t  gen;                 /* DzActor.gen at its spawn */
} DzStar;

typedef struct {
    DzActor a[DZ_ACTORS];
    DzStar  s[DZ_STARS];
} DzTable;

static __inline int dz_fresh(const DzActor *e, uint32_t tick)
{
    return e->actor && (uint32_t)(tick - e->seen) <= DZ_FRESH;
}

static __inline DzActor *dz_find(DzTable *t, const void *actor)
{
    int i;
    for (i = 0; i < DZ_ACTORS; i++) if (actor && t->a[i].actor == actor) return &t->a[i];
    return NULL;
}

/* Every tick, for each actor this PC shows from a stream: flag = the sender says dizzy, shown = drawn here
 * (not hidden). Returns DZ_SPAWN (| DZ_SOUND) when the chicks must be spawned now; *gen = the gen to give
 * them (dz_add_star). An entry not refreshed for more than DZ_FRESH ticks starts over (all off). */
static __inline int dz_set(DzTable *t, const void *actor, int flag, int shown, uint32_t tick, uint8_t *gen)
{
    DzActor *e = dz_find(t, actor);
    int on = flag && shown, r = 0, wasFlag, wasOn, i;
    if (!actor) return 0;
    if (!e) {   /* a free entry, else the stalest one */
        for (i = 0; i < DZ_ACTORS; i++) if (!t->a[i].actor) { e = &t->a[i]; break; }
        if (!e) {
            e = &t->a[0];
            for (i = 1; i < DZ_ACTORS; i++) if ((uint32_t)(tick - t->a[i].seen) > (uint32_t)(tick - e->seen)) e = &t->a[i];
        }
        memset(e, 0, sizeof *e);
        e->actor = actor;
        e->seen = tick - DZ_FRESH - 1;   /* stale: no state carried over */
    }
    wasFlag = dz_fresh(e, tick) && e->flag;
    wasOn = dz_fresh(e, tick) && e->on;
    if (on && !wasOn) { e->gen++; r = DZ_SPAWN | (wasFlag ? 0 : DZ_SOUND); }
    e->flag = (uint8_t)(flag != 0);
    e->on = (uint8_t)on;
    e->seen = tick;
    if (gen) *gen = e->gen;
    return r;
}

/* The actor is gone (its destroy): its entry and its chicks' entries are dropped. */
static __inline void dz_forget(DzTable *t, const void *actor)
{
    int i;
    if (!actor) return;
    for (i = 0; i < DZ_ACTORS; i++) if (t->a[i].actor == actor) memset(&t->a[i], 0, sizeof t->a[i]);
    for (i = 0; i < DZ_STARS; i++) if (t->s[i].actor == actor) memset(&t->s[i], 0, sizeof t->s[i]);
}

/* A chick spawned for actor with gen; 0 = no room (the caller leaves it to fade at once). */
static __inline int dz_add_star(DzTable *t, const void *task, const void *actor, uint8_t gen)
{
    int i, f = -1;
    if (!task || !actor) return 0;
    for (i = 0; i < DZ_STARS; i++) {
        if (t->s[i].task == task) { f = i; break; }   /* a reused work buffer: its old entry is stale */
        if (f < 0 && !t->s[i].task) f = i;
    }
    if (f < 0) return 0;
    t->s[f].task = task;
    t->s[f].actor = actor;
    t->s[f].gen = gen;
    return 1;
}

static __inline const DzStar *dz_star(const DzTable *t, const void *task)
{
    int i;
    for (i = 0; i < DZ_STARS; i++) if (task && t->s[i].task == task) return &t->s[i];
    return NULL;
}

static __inline void dz_drop_star(DzTable *t, const void *task)
{
    int i;
    for (i = 0; i < DZ_STARS; i++) if (task && t->s[i].task == task) memset(&t->s[i], 0, sizeof t->s[i]);
}

/* Should the chick `task`, circling `actor` (its parent as its tick reads it), keep circling at tick? */
static __inline int dz_keep(DzTable *t, const void *task, const void *actor, uint32_t tick)
{
    const DzStar *s = dz_star(t, task);
    DzActor *e;
    if (!s || s->actor != actor || !(e = dz_find(t, actor))) return 0;
    return dz_fresh(e, tick) && e->on && e->gen == s->gen;
}
