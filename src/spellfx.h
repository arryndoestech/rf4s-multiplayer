/* spellfx.h: the pure rules of replaying effects on puppets (companions.c, DESIGN.md section 7 "Spells and
 * weapon-skill effects" and section 8 "Effects"). No game memory, no Windows: tests/spellfx_test.c runs them
 * offline.
 *
 * A cast is numbered by its sender (+1 per cast, mod 256) and the newest few ride in every stream message.
 * The receiver takes over the numbering the first time it sees a stream (casts already in flight are not
 * shown), then queues each newly numbered cast and casts it on the puppet when the puppet's playback clock
 * reaches the moment of the cast (the sender's PuppetState.seq at the cast), so the effect leaves the puppet
 * in step with the cast clip; a cast whose moment is long past, or that waits too long, is dropped. */
#pragma once
#include <stdint.h>

#define SFX_EFFECT_KINDS 452      /* g_effectKindSpawnTable (+0x4CE330) entries: kind 452 is past its end */
#define SFX_DUE_LATE     60       /* a cast more than this many ticks behind the playback is dropped */
#define SFX_WAIT_MAX     180      /* a cast still waiting for its moment after this many ticks is dropped */
#define SFX_NEAR_Q12     245760   /* 60 << 12: Cure's reach (Combat_BroadcastAlertNearbyHostilesAndCompanions +0xF0A40) */

/* Effect kinds whose handler (g_effectKindSpawnTable), or what it starts, acts on other actors WITHOUT a hit
 * volume: never cast on a puppet (checked in IDA by a bounded walk, DESIGN.md section 8 "Effects are visual
 * only"):
 *   46, 47, 49..52, 324, 325, 426..428: Combat_BroadcastAlert* / Combat_BroadcastMagicHit* / Combat_CastMagicOnLowestHpCompanion
 *        (+0xF0A40..+0xF1B00): walk g_playerActor and the hostiles and apply directly (heals, alerts, hits);
 *        (46, 47, 50..52 are the players' Cure / Cure All / Medi spells: their caster-side visual is replayed
 *        by sfx_party_kind instead);
 *   246, 247, 319..323, 352: Monster_SpawnLeveledAndTrackInKillList (+0x138C80): real monsters here;
 *   348: Player_gainEXP and ItemDrop_SpawnInWorld;
 *   100, 116, 117, 211, 229, 230, 236, 239..245, 252, 253, 315, 326..332, 358, 359: dispatch slot 41's
 *        Effect_AttackActionTrigger_Tick (+0x10AD60) starts combat actions (grabs) on the caster;
 *   118, 129, 213..215, 225, 226, 263, 264: their ticks cast further kinds (Effect_ApplyByKindAndSpawn) later;
 *   164, 203, 309, 310: read g_playerActor (a random ally, homing to the player); 313: camera;
 *   380..383: read game flags (not in any shipped timeline). */
static int sfx_kind_replayable(uint16_t k)
{
    if (k >= SFX_EFFECT_KINDS) return 0;
    switch (k) {
    case 46: case 47: case 49: case 50: case 51: case 52: case 324: case 325: case 426: case 427: case 428:
    case 246: case 247: case 319: case 320: case 321: case 322: case 323: case 352:
    case 348:
    case 100: case 116: case 117: case 211: case 229: case 230: case 236: case 239: case 240: case 241: case 242:
    case 243: case 244: case 245: case 252: case 253: case 315: case 326: case 327: case 328: case 329: case 330:
    case 331: case 332: case 358: case 359:
    case 118: case 129: case 213: case 214: case 215: case 225: case 226: case 263: case 264:
    case 164: case 203: case 309: case 310: case 313:
    case 380: case 381: case 382: case 383:
        return 0;
    }
    return 1;
}

/* The players' healing spells: their kind handlers heal the caster's party (g_playerActor) directly, so the
 * kind is never cast on a puppet; only what the caster's PC shows is rebuilt. Each runs
 * MagicEffect_TriggerByDispatchIndex(task, slot, payload) (+0xED210) on the caster (payload: x, y, depth at
 * +0, +4, +8, the word at +24) after a sound at the caster, then (companions) on each party companion:
 *   46 Cure       (+0xF0A40): sound 0x100225D, slot 14, +24 = 2048; companions within 60 units (octagonal), +40 = caster
 *   47 Cure All   (+0xF0D80): sound 0x100225D, slot 14, +24 = 3072; every companion, +40 = caster
 *   48 Master Cure(+0xF0FC0): sound 0x100225D, slot 14, +24 = 4096; the caster only
 *   50..52 Medi*  (+0xF1240): sound 0x1002263, slot 15, +24 = 2048; every companion, the sound again at each
 * Slot 14 (MagicEffect_SpawnInit3LayerBurstAndAssignTick +0x102DA0) heals its parent through the contact branch
 * of EffectTask_BindDescriptorAndApply and shows the number; slot 15 (+0x1030B0, MagicCureTask_Tick) clears the
 * parent's status bits after 60 frames. On a puppet only the bursts are wanted: the caller hides the parent's
 * stats block (+0x130) for the call, which skips that branch (no heal, no number). */
typedef struct {
    uint8_t  slot;          /* g_magicEffectSpawnDispatchTable (+0x4CDBA0) index */
    uint32_t sound;         /* Sfx_PlayAtWorldPos id at the caster */
    int32_t  w24;           /* payload +24 */
    uint8_t  companions;    /* also on the caster's party companions */
    uint8_t  nearOnly;      /* companions only within SFX_NEAR_Q12 */
    uint8_t  soundEach;     /* the sound again at each companion */
    uint8_t  srcAt40;       /* companions' payload +40 = the caster */
} SfxParty;

static int sfx_party_kind(uint16_t k, SfxParty *o)
{
    SfxParty p;
    p.slot = 14; p.sound = 0x100225Du; p.w24 = 2048; p.companions = 1; p.nearOnly = 0; p.soundEach = 0; p.srcAt40 = 1;
    switch (k) {
    case 46: p.nearOnly = 1; break;
    case 47: p.w24 = 3072; break;
    case 48: p.w24 = 4096; p.companions = 0; break;
    case 50: case 51: case 52: p.slot = 15; p.sound = 0x1002263u; p.soundEach = 1; p.srcAt40 = 0; break;
    default: return 0;
    }
    if (o) *o = p;
    return 1;
}

/* Action ids of anim-event op 42 (AnimEvent_Op42_TriggerActionAtActorPos +0xAC8B0: Action_TriggerAttacker on
 * the actor's task, payload = its x, y, depth) in the players' shipped timelines (as_atk_* other than the
 * monster m_* / mb_* files: the weapon skills, charge attacks and ex moves): 48..57, 59, 60, 66..70, 92, 94.
 * Their constructors (g_actionConstructorTable +0x4C74E0) and ticks were walked in IDA: sprite tasks
 * (slashes, shockwaves, launches) that read only their parent's position and facing +0x9E; no player-bit
 * test, no g_playerActor or ActorInner read, no hit volume (action tasks are no actors). */
static int sfx_action_replayable(uint16_t id)
{
    return (id >= 48 && id <= 57) || id == 59 || id == 60 || (id >= 66 && id <= 70) || id == 92 || id == 94;
}

/* Monster_DistanceToTileTarget (+0x246EE0): the octagonal distance Cure uses for its companions */
static int32_t sfx_oct_dist(int32_t dx, int32_t dy)
{
    int64_t a = dx < 0 ? -(int64_t)dx : dx, b = dy < 0 ? -(int64_t)dy : dy;
    if (a <= b) return (int32_t)(((1629 * a) >> 12) + ((3934 * b) >> 12));
    return (int32_t)(((3934 * a) >> 12) + ((1629 * b) >> 12));
}

/* ---------------------------------------------------------------- healing other players (partyheal, 2026-10-22)
 * On the caster's PC Cure, Cure All and Medi* reach only g_playerActor (the caster and its companions): another
 * player's puppet is never in it. The caster's PC decides, with each spell's own reach, which other players and
 * which of their party companions (as their puppets stand on the caster's PC) the spell reaches as if they were
 * party members, and sends each such player one message; that player's PC applies the heal / cure to its own
 * actors (DESIGN.md section 7 "Healing other players").
 * The party loops of the kind handlers (checked in IDA), while the CASTER's task does not tick
 * Player_DeathTickCallback (+0x17A440, Player_IsTickingDeathCallback +0x17A910 on the caster, e.g. +0xF0AF4):
 * Cure +0xF0A40 dispatches slot 14 on each other g_playerActor within 0x3C000 (60 << 12, Monster_DistanceToTileTarget
 * +0x246EE0) of the caster; Cure All +0xF0D80 and Medi* +0xF1240 on every other member, any distance; Master Cure
 * +0xF0FC0 on the caster only. A member at HP 0 is not skipped (a knocked-out companion gets up healed). */
#define SFX_REACH_NONE 0   /* the caster only (Master Cure), or no healing spell */
#define SFX_REACH_NEAR 1   /* party members within SFX_NEAR_Q12 (octagonal) of the caster: Cure */
#define SFX_REACH_MAP  2   /* every party member on the map: Cure All, Medi* */
static int sfx_heal_reach(uint16_t k)
{
    SfxParty p;
    if (!sfx_party_kind(k, &p) || !p.companions) return SFX_REACH_NONE;
    return p.nearOnly ? SFX_REACH_NEAR : SFX_REACH_MAP;
}

/* a target dx / dy (Q12) from the caster is reached */
static int sfx_heal_in_reach(int reach, int32_t dx, int32_t dy)
{
    if (reach == SFX_REACH_MAP) return 1;
    if (reach == SFX_REACH_NEAR) return sfx_oct_dist(dx, dy) < SFX_NEAR_Q12;
    return 0;
}

/* The row of a kind in rf3ParamMagic (archive 14817 = 0x39E1, nsFileArchive_GetData +0x241D70): 148 bytes at
 * data + 28 + 148 * kind. Shipped rows: 46 Cure (-50, 0, 4096), 47 Cure All (-500, 0, 6144), 48 Master Cure
 * (-8000, 0, 20480), 50..52 Medi* (0, 0, 0). */
typedef struct {
    int32_t base;      /* +32: HP change (negative = heal) */
    int32_t pct;       /* +36: nonzero = a share of the target's hp_max (Q12) instead */
    int32_t scale;     /* +40: Q12 factor of the caster's magic */
} SfxMagicRow;

/* what the formula reads from the caster (EffectTask_BindDescriptorAndApply's caster = payload +40, else the
 * target; for a party member of Cure / Cure All it is the caster) */
typedef struct {
    int      player;   /* caster +0x10 & 1 */
    int      skills;   /* caster +0x138 (SkillSlot_t[], 8 bytes each) is set */
    uint16_t skill12;  /* skills[12].level (+0x138 -> +0x60) */
    int32_t  intel;    /* caster stats (+0x130) +0x14 int_base */
    int32_t  mat;      /* caster stats +0x24 mat_total */
} SfxCaster;

/* The HP change of a party member, as the contact branch of EffectTask_BindDescriptorAndApply (+0xED593..
 * +0xED6F2) computes it before Actor_DecrementHP (+0xB1C60): 0 = this kind changes no HP (Medi*); 1 = *amount
 * (Actor_DecrementHP's argument, negative = heal); 2 = a share of the target's hp_max, *pct (Q12): the target
 * applies -(hp_max * pct >> 12). tbl = g_effectLevelDamageTable (+0x4BB7B0, i16[11]), indexed by
 * g_currentEffectLevel (above 10: 9). */
static int sfx_heal_amount(uint16_t kind, const SfxMagicRow *r, const SfxCaster *c, uint16_t level, const int16_t tbl[11],
                           int32_t *amount, int32_t *pct)
{
    int32_t v;
    *amount = 0; *pct = 0;
    if (r->base >= 0 && (uint16_t)(kind - 46) > 2) return 0;
    if (r->pct) {
        int64_t t = r->pct;
        if (c->player && c->skills) t = ((40LL * c->skill12 + 256) * t) >> 12;
        *pct = (int32_t)t;
        return 2;
    }
    if (c->player && c->skills) {
        int32_t s = (int32_t)(((40LL * c->skill12 + 0x2000) * (int64_t)r->scale) >> 12) + r->scale;
        v = r->base - (int32_t)(((int64_t)s * c->intel) >> 12);
    } else v = r->base - (int32_t)(((int64_t)r->scale * c->mat) >> 12);
    v -= tbl[level > 10 ? 9 : level];
    *amount = v;
    return 1;
}

/* the target's share heal: -(hp_max * pct >> 12), hp_max read unsigned (+0xED653) */
static int32_t sfx_heal_share(uint32_t hpMax, int32_t pct)
{
    return -(int32_t)(((int64_t)hpMax * pct) >> 12);
}

/* The target's PC takes a heal once: the first from a caster, then only a serial after the last taken. */
static int sfx_heal_new(int *init, uint16_t *last, uint16_t serial)
{
    if (*init && (int16_t)(uint16_t)(serial - *last) <= 0) return 0;
    *init = 1;
    *last = serial;
    return 1;
}

/* How many casts of a message are new: 0 the first time (*init set, the numbering taken over: what is already
 * in flight is not shown), 0 for a number that went backwards (an older message), else the count, at most
 * `keep` (the casts the message carries; more were lost). *last is advanced. */
static int sfx_new_casts(int *init, uint8_t *last, uint8_t now, int keep)
{
    uint8_t d;
    if (!*init) { *init = 1; *last = now; return 0; }
    d = (uint8_t)(now - *last);
    if (!d || d >= 128) return 0;
    *last = now;
    return d < keep ? d : keep;
}

/* A queued cast: past = the puppet's playback clock minus the cast's moment (sender ticks), waited = ticks it
 * has been queued, visible = the puppet exists and is shown. */
#define SFX_WAIT 0
#define SFX_CAST 1
#define SFX_DROP 2
static int sfx_due(int visible, double past, uint32_t waited)
{
    if (!visible) return SFX_DROP;                    /* despawned or hidden (a scene here, the sender hidden) */
    if (past > (double)SFX_DUE_LATE) return SFX_DROP; /* long gone on the sender's PC (a late message) */
    if (past >= 0.0) return SFX_CAST;
    return waited >= SFX_WAIT_MAX ? SFX_DROP : SFX_WAIT;
}

/* The pair rule for a player puppet's replayed effects (pvp.c's pair handler asks companions_pair_filter
 * first). depthA / depthB = task levels between a puppet body and the volume's owner (0 = the body itself,
 * -1 = not in a body's subtree); targetMonsterOrPuppet = the target is a field monster or remote player body.
 * 0 = not ours; 1 = never a hit (nothing recorded); 2 = counted without the handler: the game marks
 * the projectile's volume connected (so it bursts or stops as it does on the caster's PC on the same
 * monster) and nothing happens to the monster here (its hit is the caster's, through monsters.c). The body's
 * own volumes (depth 0: friendly fire, solid players, monsters.c's hurt volume) are not touched. */
static int sfx_pair_rule(int depthA, int depthB, int targetMonsterOrPuppet)
{
    if (depthB >= 1) return 1;
    if (depthA >= 1) return targetMonsterOrPuppet ? 2 : 1;
    return 0;
}
