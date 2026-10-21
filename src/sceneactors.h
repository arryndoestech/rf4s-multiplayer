/* sceneactors.h: the pure rules and the wire layout of the v11 event-actor stream (MK_EACTORS, DESIGN.md
 * section 10, "Event actors for everyone"), shared by monspawn.c and tests/scenefight_test.c. No game
 * memory is read here.
 *
 * Every event actor a scene spawned on a PC (a record of g_eventActorMng: props, NPC-like characters,
 * talkable props after op 181, scripted monsters and figures) is streamed by that PC to the others on its
 * place; each of them shows a visual-only copy (no AI, no hit / talk volumes, in no game list) unless its
 * own event actor list has a live record of the same key and char (its own scene's actor: never a second
 * copy). Fights (a live monster or boss that is not under script control and not a prop) stay with the
 * scene-fight rules of monsters.c / monspawn.c (scenefight.h). */
#pragma once
#include <stdint.h>

#pragma pack(push, 1)
/* one streamed event actor (44 bytes) */
typedef struct {
    uint16_t key;        /* record +0: the event key the scene addresses it by */
    uint16_t char_id;    /* record +2 (= actor +0x08) */
    uint8_t  flags;      /* EAF_* */
    uint8_t  slot;       /* record index on the sender (informational) */
    uint8_t  alpha;      /* EAF_ALPHA: model node +1332 x 255 (op 171 SceneNode_SetAlpha) */
    uint8_t  salpha;     /* EAF_SALPHA: sprite +964 bits 16..20 (op 171 on a sprite actor), 0..31 */
    int32_t  x, y;       /* actor +0x58 / +0x5C, Q12 */
    int32_t  z;          /* actor +0x50 height offset, Q12 */
    int32_t  depth;      /* actor +0x60 */
    uint16_t facing;     /* actor +0x9C */
    uint16_t model_yaw;  /* actor +0xA2 */
    uint16_t anim;       /* actor +0x1D0: current clip archive (absolute file index), 0 = none */
    uint16_t anim_ord;   /* actor +0x1CC */
    float    anim_time;  /* node +392 */
    int16_t  rate_q8;    /* node +384, Q8 */
    uint16_t reserved;
    int32_t  scale;      /* actor +0x88 (op 176 writes +0x88/+0x8C/+0x90 alike), Q12 */
} EaState;
/* after the MonMsgHdr (kind MK_EACTORS, count = records in this message) */
typedef struct {
    uint32_t tick;       /* sender's mp_tick() (the stamp) */
    uint8_t  flags;      /* EAH_* */
    uint8_t  reserved[3];
} EaHdr;
#pragma pack(pop)
typedef char ea_state_size_check[(sizeof(EaState) == 44) ? 1 : -1];
typedef char ea_hdr_size_check[(sizeof(EaHdr) == 8) ? 1 : -1];

#define EAF_HIDDEN     0x01   /* actor control +0x238 bit 4 (op 171 alpha 0, a hidden actor) or flags +0x10 0x10000000 */
#define EAF_LOOP       0x02   /* node +8 bit 4: the clip loops (op 167's loop argument) */
#define EAF_PROP       0x04   /* actor +0x10 bit 2, NPC class (on a monster char: op 181 made it a talkable prop; informational) */
#define EAF_SCRIPT     0x08   /* actor +0x234 bit 0x80: under script control (op 173; informational) */
#define EAF_ALPHA      0x10   /* alpha is valid (a model node with its resource) */
#define EAF_SALPHA     0x20   /* salpha is valid (a sprite actor) */
#define EAF_SPRITE     0x40   /* node kind 2 (a 2D sprite: its frame animation runs by itself on the copy) */

#define EAH_FULL       0x01   /* this message is the sender's whole set: a copy of the sender's not listed goes */

#define EA_PER_MSG     24     /* 12 + 8 + 24 x 44 = 1076 bytes <= NET_MAX_UNREL (1188) */
#define EA_SEND_EVERY  2      /* ticks between messages while something changed (30 Hz) */
#define EA_KEEPALIVE   15     /* ticks between messages while nothing changed */
#define EA_STALE       60     /* receiver ticks without a state: the copy goes */
#define EA_DELAY       6.0    /* copies play this many sender ticks behind the newest state */
#define EA_RING        6

/* a char a receiver can spawn a copy of the way EventActorMng_Tick (+0x1D36A0) spawns it, through
 * Actor_SpawnAtPos (+0x15A4E0): 1..47 Npc_BuildCharNpcActorTask, 48..253 / 359..391 Actor_SpawnByCharId,
 * 254..348 Npc_SpawnCharEventActor. Not 0 (the player) and not 349..358 (Actor_SpawnAtPos starts a
 * companion-type AI script for those; no scene spawns them) */
static __inline int ea_char_ok(uint32_t c)
{
    return (c >= 1 && c < 349) || (c >= 359 && c < 392);
}

/* ... and no spawn side effect a copy cannot undo: Actor_SpawnByCharId starts effects / actions for the
 * boss chars 202 / 203 (kind 0x1C2), 225 (0x1C3), 238 (action 0xC6), 240 / 241 (0xA5 / 0xA6) and 242..245
 * (0xC2 / 0xC3) in the actor's task subtree (their volumes could hit this PC's player; companions.c filters
 * them for its puppets), Npc_SpawnCharEventActor (+0x15CA10) action 0x6C for 297..299 */
static __inline int ea_copy_char_ok(uint32_t c)
{
    if (!ea_char_ok(c)) return 0;
    if (c == 202 || c == 203 || c == 225 || c == 238 || c == 240 || c == 241 || (c >= 242 && c <= 245)) return 0;
    return !(c >= 297 && c <= 299);
}

/* the monster char range of monsters.c (share_filter), chests (141..143) left out */
static __inline int ea_monster_char(uint32_t c)
{
    return ((c >= 48 && c <= 253) || (c >= 359 && c < 392)) && !(c >= 141 && c <= 143);
}

/* sender: is the actor of a live event record streamed? aflags = actor +0x10, ctl = actor +0x234, hp =
 * stats +0 (hasStats 0: none), shared = monsters.c streams or mirrors it, gone = marked for destruction /
 * fading, hasNode = actor +0x18 set. A fight (a live monster or boss that is no prop and not under script
 * control) belongs to the scene-fight rules; a dying monster is not shown either */
static __inline int ea_stream_ok(uint32_t c, uint32_t aflags, uint32_t ctl, int hasStats, int32_t hp,
                                 int shared, int gone, int hasNode)
{
    if (gone || !hasNode || shared || !ea_copy_char_ok(c)) return 0;
    if (aflags & (1 | 0x200)) return 0;                       /* a player / companion class actor */
    if (ea_monster_char(c) && hasStats) {
        if (hp <= 0) return 0;
        if (!(aflags & 2) && !(ctl & 0x80)) return 0;        /* a fight: monsters.c / monspawn.c */
    }
    return 1;
}

/* sender: does a record differ from what was sent last (anything but the clip time)? */
static __inline int ea_changed(const EaState *a, const EaState *b)
{
    return a->key != b->key || a->char_id != b->char_id || a->flags != b->flags || a->x != b->x || a->y != b->y
        || a->z != b->z || a->depth != b->depth || a->facing != b->facing || a->model_yaw != b->model_yaw
        || a->anim != b->anim || a->anim_ord != b->anim_ord || a->rate_q8 != b->rate_q8 || a->scale != b->scale
        || a->alpha != b->alpha || a->salpha != b->salpha;
}

/* sender: send now? changed: a record differs or the set changed; since = ticks since the last message */
static __inline int ea_send_due(int changed, uint32_t since)
{
    return since >= (changed ? (uint32_t)EA_SEND_EVERY : (uint32_t)EA_KEEPALIVE);
}

/* receiver: a copy of (key, char) shown from player cur (-1 none) receives a state from player `from`:
 * take it from `from`? The current source is kept while it still streams (no flicker between two PCs that
 * both stream the same actor: both ran the same map scene); a stale one gives way */
static __inline int ea_take_source(int cur, int curFresh, int from)
{
    return cur < 0 || cur == from || !curFresh;
}

/* receiver: show a copy now? ownHas: this PC's own event actor list has a live record of the same key and
 * char (its own scene's actor: no second copy); settled: on this place long enough; localScene: a scene of
 * this PC's own runs (mp_local_scene(0); copies are hidden then, and no new one is spawned) */
static __inline int ea_spawn_ok(int ownHas, int settled, int localScene)
{
    return !ownHas && settled && !localScene;
}

/* receiver: after a message from the copy's source: does it go? (a whole set without it) */
static __inline int ea_full_drops(int fullSet, int listed)
{
    return fullSet && !listed;
}

/* receiver: the playback clock of one source (sender ticks), advanced once per local tick and pulled
 * towards newest - EA_DELAY; never ahead of the newest state */
static __inline double ea_play_step(double play, int valid, uint32_t newest)
{
    double target = (double)newest - EA_DELAY, err;
    if (!valid) return target;
    play += 1.0;
    err = target - play;
    if (err > 60.0 || err < -60.0) play = target;
    else play += err * 0.1;
    if (play > (double)newest) play = (double)newest;
    return play;
}

typedef struct { uint32_t stamp; uint8_t have; EaState s; } EaRingEnt;

/* receiver: the state to show at play: the newest state at or before it (A), blended towards the next one
 * (B) for position, height and facing (not across a jump of 64 units or more); the clip, its flags and
 * the others from B once halfway. *stampA = A's stamp, *bracketed = a B exists (the clip time is
 * interpolated; without one the clip runs on by itself and its time is written once per new A). 0 = no
 * state yet */
static __inline int ea_sample(const EaRingEnt *ring, int n, double play, EaState *out, uint32_t *stampA, int *bracketed)
{
    const EaRingEnt *A = 0, *B = 0;
    float t;
    int i;
    for (i = 0; i < n; i++) {
        const EaRingEnt *r = &ring[i];
        if (!r->have) continue;
        if ((double)r->stamp <= play) { if (!A || (int32_t)(r->stamp - A->stamp) > 0) A = r; }
        else if (!B || (int32_t)(r->stamp - B->stamp) < 0) B = r;
    }
    if (!A) { A = B; B = 0; }                  /* nothing old enough yet: the oldest we have */
    if (!A) return 0;
    *out = A->s;
    *stampA = A->stamp;
    *bracketed = B != 0;
    if (!B || B->stamp == A->stamp) return 1;
    t = (float)((play - (double)A->stamp) / (double)(B->stamp - A->stamp));
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    {
        int64_t dx = (int64_t)B->s.x - A->s.x, dy = (int64_t)B->s.y - A->s.y;
        if (dx < (64 << 12) && dx > -(64 << 12) && dy < (64 << 12) && dy > -(64 << 12)) {
            out->x = A->s.x + (int32_t)((float)dx * t);
            out->y = A->s.y + (int32_t)((float)dy * t);
            out->z = A->s.z + (int32_t)((float)(B->s.z - A->s.z) * t);
            out->facing = (uint16_t)(A->s.facing + (int16_t)((float)(int16_t)(B->s.facing - A->s.facing) * t));
        }
    }
    if (A->s.anim == B->s.anim && B->s.anim_time >= A->s.anim_time)
        out->anim_time = A->s.anim_time + (B->s.anim_time - A->s.anim_time) * t;
    if (t >= 0.5f) {
        out->anim = B->s.anim; out->anim_ord = B->s.anim_ord; out->flags = B->s.flags; out->rate_q8 = B->s.rate_q8;
        out->alpha = B->s.alpha; out->salpha = B->s.salpha; out->scale = B->s.scale;
        if (A->s.anim != B->s.anim) out->anim_time = B->s.anim_time;
    }
    return 1;
}
