/* pvp_crate.h: which thrown map objects hit another player with friendly fire on (pvp.c on_puppet_hit;
 * DESIGN.md section 11 "Thrown crates"). Pure logic, no game access: tests/pvp_crate_test.c.
 *
 * A crate (char 143) or a theatre table / chair (chars 1064..1066) is a carriable map object: +0x10 bit
 * 0x2000000, and 0x2000 from Map_SpawnEntityByCategoryAndIdx (+0x13FB1C), so Item_ApplyThrowVelocity
 * (+0xEA960) gives it an attack volume of its own (AttackInfo_AllocOrInitForActor +0xA1E80: owner = the
 * object, handler Combat_ResolveHit) with the thrower's channel and test mask. What it meets in flight is
 * hit by the object itself; Combat_ResolveHit (+0xA2A50) gives an f9 crate (+0x10 bit 0x1000000) the
 * water-floating state (Actor_BeginWaterFloatingState, call +0xA372C after the bit test at +0xA371F)
 * and returns before the damage, so it hurts nothing. */
#pragma once
#include <stdint.h>

#define PCR_F_ITEM       0x10u        /* an item actor: item_hit / thrown items, not this */
#define PCR_F_PROJECTILE 0x100u       /* a spell / projectile: its owner chain, not this */
#define PCR_F_CARRIABLE  0x2000000u   /* crate, theatre table / chair */
#define PCR_F_F9         0x1000000u   /* the flagless "f9" crates: no damage */

enum { PCR_NOT = 0, PCR_HIT = 1, PCR_NO_DAMAGE = 2 };

/* flags: the attack volume's owner's +0x10; thrown_by_me: its +0x108 (the carrier / thrower) is this
 * PC's player */
static __inline int pcr_classify(uint32_t flags, int thrown_by_me)
{
    if (!(flags & PCR_F_CARRIABLE) || (flags & (PCR_F_ITEM | PCR_F_PROJECTILE)) || !thrown_by_me) return PCR_NOT;
    return (flags & PCR_F_F9) ? PCR_NO_DAMAGE : PCR_HIT;
}

/* One hit per flight and player: the throw gives the object's attack volume a new serial (+4,
 * AttackInfo_AllocOrInitForActor), so (serial, victim) names "this flight met this player". */
#define PCR_SEEN 8
typedef struct { uint32_t serial[PCR_SEEN]; uint8_t victim[PCR_SEEN]; int next; } PcrSeen;

/* 1 = first time this flight meets this player (now remembered), 0 = seen already. victim 1..3. */
static __inline int pcr_first(PcrSeen *s, uint32_t serial, int victim)
{
    int i;
    for (i = 0; i < PCR_SEEN; i++)
        if (s->victim[i] == (uint8_t)victim && s->serial[i] == serial) return 0;
    s->serial[s->next] = serial;
    s->victim[s->next] = (uint8_t)victim;
    s->next = (s->next + 1) % PCR_SEEN;
    return 1;
}
