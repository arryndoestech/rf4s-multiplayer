/* lvlscale.h: the arithmetic of the "monsters gain levels with more players" session option (DESIGN.md
 * section 10, "Level scaling with the player count"; section 14 option `lvl_scale`, values
 * `lvl_scale_monsters` / `lvl_scale_bosses`), shared by monsters.c and tests/lvlscale_test.c. No game
 * memory is read here.
 *
 * A monster's stats come from its level. Actor_AdvanceLevelByDays (+0xB32D0, (actor, levels)) raises
 * stats +0x1B8 (level) one by one: per level the base HP +0x1A4 grows by a random 15..34 (30..59 from
 * level 20) plus the g_levelStatBracketTable (+0x9ED420, 28-byte rows: level, atk, mat, def, mdf, hp, xp)
 * share of the bracket, scaled by the template's growth percents; the kill XP +0x1BC (stats +444) grows
 * by the bracket's xp share; str / int / vit (+0x1AC / +0x1B0 / +0x1B4, low 24 bits) get 6..12 random
 * points per level; at the end atk / def / mat / mdf (+0x1C4 / +0x1C6 / +0x1C8 / +0x1CA, u16) get the summed
 * bracket shares (+0xB398C..+0xB3A08), Actor_RecomputeStats (+0xB0180) rebuilds the totals, the will and
 * crit resists (+0x30 / +0x4C) get +8 / +4 once per CALL (+0xB3A27..+0xB3A69, not per level) and current HP
 * grows by the HP gained (a fresh spawn stays unhurt). The stats grow faster than the level (about
 * level^1.6..2 in the table), so a PERCENT of the level gives a similar difficulty step at every level,
 * where a fixed number of levels would be +30 % at level 10 and +1 % at level 300. */
#pragma once
#include <stdint.h>

#define LVS_PCT_MAX    50          /* percent of the level added per extra player, panel range */
#define LVS_PCT_STEP   5
#define LVS_PCT_DEF    10          /* default for monsters and bosses: about +15..20 % attack, defence and HP per extra player */
#define LVS_ADD_MAX    255         /* most levels added to one monster (MonState.lvl_added is a u8) */
#define LVS_LEVEL_CAP  49999       /* Item_UseOnActor's level-up item stops at 0xC34F (+0xB47BA) */
#define LVS_STAT24     0xFFFFFFu   /* str / int / vit: the low 24 bits are the value (Actor_AdvanceLevelByDays masks them) */

static __inline int lvs_pct_clamp(int v)
{
    if (v < 0) v = 0;
    if (v > LVS_PCT_MAX) v = LVS_PCT_MAX;
    return (v + LVS_PCT_STEP / 2) / LVS_PCT_STEP * LVS_PCT_STEP;
}

/* levels to add to a monster of `level` with `players` in the session: pct % of the level per player
 * beyond the first, rounded, at least 1 while the factor is not 0, at most LVS_ADD_MAX and up to the cap */
static __inline int lvs_add_levels(int level, int pct, int players)
{
    int64_t k;
    if (players < 2 || pct <= 0 || level <= 0 || level >= LVS_LEVEL_CAP) return 0;
    k = ((int64_t)level * pct * (players - 1) + 50) / 100;
    if (k < 1) k = 1;
    if (k > LVS_ADD_MAX) k = LVS_ADD_MAX;
    if (level + k > LVS_LEVEL_CAP) k = LVS_LEVEL_CAP - level;
    return (int)k;
}

/* scale a monster the authority starts tracking? As hps_should_scale: the option is on, more than one
 * player, the factor is not 0, not tracked or mirrored here on this visit, unhurt (a fresh spawn) */
static __inline int lvs_should_scale(int on, int players, int pct, int32_t hp, int32_t max, int seen)
{
    return on && players >= 2 && pct > 0 && !seen && max > 0 && hp == max;
}

/* a summon or minion copies its caster's level: Monster_SpawnMinionAtActorPosition (+0x1E5C99) the same,
 * the summon effects 15/16 (+0xFD13B) or 7/8 (+0xFDE10) of it. Does `level` look like one made from a
 * caster that was raised to `raised`? (Then it carries the raise already.) */
static __inline int lvs_summon_like(int level, int raised)
{
    if (raised <= 0 || level <= 0) return 0;
    return level == raised || level == raised - raised / 16 || level == raised - raised / 8;
}

/* the fields Actor_AdvanceLevelByDays raises (stats +0x1A4 .. +0x1CA) */
typedef struct {
    int32_t  hp;                   /* +0x1A4 base HP */
    uint32_t str, intl, vit;       /* +0x1AC / +0x1B0 / +0x1B4 (low 24 bits) */
    uint16_t level;                /* +0x1B8 */
    uint32_t xp;                   /* +0x1BC kill XP (stats +444) */
    uint16_t atk, def, mat, mdf;   /* +0x1C4 / +0x1C6 / +0x1C8 / +0x1CA */
} LvsBase;

typedef struct { int32_t hp, str, intl, vit, level, xp, atk, def, mat, mdf; } LvsDelta;

static __inline LvsDelta lvs_diff(const LvsBase *before, const LvsBase *after)
{
    LvsDelta d;
    d.hp = after->hp - before->hp;
    d.str = (int32_t)(after->str & LVS_STAT24) - (int32_t)(before->str & LVS_STAT24);
    d.intl = (int32_t)(after->intl & LVS_STAT24) - (int32_t)(before->intl & LVS_STAT24);
    d.vit = (int32_t)(after->vit & LVS_STAT24) - (int32_t)(before->vit & LVS_STAT24);
    d.level = (int32_t)after->level - before->level;
    d.xp = (int32_t)(after->xp - before->xp);
    d.atk = (int32_t)after->atk - before->atk;
    d.def = (int32_t)after->def - before->def;
    d.mat = (int32_t)after->mat - before->mat;
    d.mdf = (int32_t)after->mdf - before->mdf;
    return d;
}

static __inline int64_t lvs_clamp64(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : v > hi ? hi : v; }
static __inline uint32_t lvs_sub24(uint32_t v, int32_t d)   /* the value bits only, the flags above kept */
{
    return (v & ~LVS_STAT24) | (uint32_t)lvs_clamp64((int64_t)(v & LVS_STAT24) - d, 0, LVS_STAT24);
}
static __inline uint16_t lvs_sub16(uint16_t v, int32_t d) { return (uint16_t)lvs_clamp64((int64_t)v - d, 0, 0xFFFF); }

/* undo an earlier raise of `d` (a raised monster became a companion) */
static __inline void lvs_undo(LvsBase *b, const LvsDelta *d)
{
    b->hp = (int32_t)lvs_clamp64((int64_t)b->hp - d->hp, 1, 999999999);
    b->str = lvs_sub24(b->str, d->str);
    b->intl = lvs_sub24(b->intl, d->intl);
    b->vit = lvs_sub24(b->vit, d->vit);
    b->level = (uint16_t)lvs_clamp64((int64_t)b->level - d->level, 1, 0xFFFF);
    b->xp = (uint32_t)lvs_clamp64((int64_t)b->xp - d->xp, 0, 0xFFFFFFFFll);
    b->atk = lvs_sub16(b->atk, d->atk);
    b->def = lvs_sub16(b->def, d->def);
    b->mat = lvs_sub16(b->mat, d->mat);
    b->mdf = lvs_sub16(b->mdf, d->mdf);
}

/* the level the tame roll sees (MonsterTame_RollAttemptWithItem +0x97187: chance >> (gap / 2) for a
 * monster above the player): the natural one while the raise is still in place, else the current one */
static __inline int lvs_tame_level(int cur, int raised, int added)
{
    return (added > 0 && cur == raised && cur > added) ? cur - added : cur;
}
