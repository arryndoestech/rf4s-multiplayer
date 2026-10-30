/* pvp.c: optional friendly fire (PvP) between players. See pvp.h and DESIGN.md section 8.
 *
 * Hit system recap (HitTask_Tick +0x243260): every frame, actors register hit volumes (448-byte
 * records: actor +0xE8 body, +0xF0 AttackInfo, +0xF8) with HitTask_RegisterChildTaskInChannels
 * (+0x243000). Volume +0x8A is its channel bit, +0x8B the channels it tests as an attacker.
 * Players/companions: body ch0 (tests 0,2), weapon ch1 (tests ch2). Monsters/NPC bodies: ch2.
 * Monster weapons: ch3 (tests ch0). Channel 7 is never used by the game.
 *
 * Here: the puppet's (otherwise unregistered) body volume goes into ch7 only, testing nothing, and
 * only slot 0's AttackInfo gets test bit 7 - so monsters, companions, NPCs, thrown items and other
 * players' things never touch it. Spells copy the caster's +0x8A/+0x8B at spawn
 * (EffectTask_BindDescriptorAndApply +0xED450), so slot 0's spells hit puppets too.
 * The attacker's handler call (call [a+0x98] = Combat_ResolveHit) is patched to go through
 * pvp_pair_cb, which keeps Combat_ResolveHit away from the puppet. */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#include "rf4s.h"
#include "patch.h"
#include "pvp.h"
#include "options.h"
#include "companions.h"
#include "grounditems.h"
#include "pvp_crate.h"
#include "netguard.h"   /* secgame: checks on received values (DESIGN.md section 21.2) */

/* puppet.c accessors (declared in puppet.h; repeated here so pvp.c does not depend on its other contents) */
extern void *puppet_actor(int peer);          /* live body of peer 1..3, NULL if none or despawning */
extern int   puppet_player_of(void *actor);   /* peer index 1..3 of a puppet body, 0 if not a puppet */
extern int   puppet_flags(int peer);          /* PST_* of its newest fresh state, -1 none */
#define PST_STUNNED 0x40                       /* puppet.h */
extern void  puppet_set_hold_pose(int mode);  /* the local player's carry clips (glove grab) */
#define PUPPET_HOLD_OFF   0                    /* puppet.h */
#define PUPPET_HOLD_ON    1
#define PUPPET_HOLD_THROW 2

/* ---------------------------------------------------------------- RF4S.exe RVAs */
#define PVP_RVA_g_playerActor           0xE15078
#define PVP_RVA_g_currentMapTask        0xE15188
#define PVP_RVA_g_currentScene          0xE98FA8
#define PVP_RVA_g_globalGameStateFlags  0xE94F6C
#define PVP_RVA_g_currentRoomId         0x9EC578
#define PVP_RVA_g_hitTaskScratchState   0xE9E778   /* -> HitScratch: +0 pool (256 ptrs), +0x30 u16 count */

#define PVP_RVA_PairCallSite            0x2440BC   /* in Hit_InvokePairHandlersAndRecordRecentHitId: mov rax,[rbx+98h] .. call rax */
#define PVP_RVA_Combat_ResolveHit       0xA2A50    /* (attack_vol, target_vol) -> 0 applied, 1 rejected */
#define PVP_RVA_HitTask_Register        0x243000   /* HitTask_RegisterChildTaskInChannels(vol) */
#define PVP_RVA_Action_TriggerAttacker  0xB55B0    /* (task, kind, payload[112]) hit spark (2) / flash (3) */
#define PVP_RVA_DamageNumber_Spawn      0xB57F0    /* (actor, value, x_q12, y_q12, kind, 24, 0) */
#define PVP_RVA_Player_CheckStatusFlag  0xB24C0    /* (actor, mask) -> accessory special bits & mask */
#define PVP_RVA_Sfx_PlayAtWorldPos      0xA4770    /* (id, x_q12, y_q12, volume) */

static const struct { uint32_t rva; uint8_t b[10]; const char *name; } s_sig[] = {
    { PVP_RVA_Combat_ResolveHit,      {0x48,0x89,0x5C,0x24,0x18,0x55,0x56,0x57,0x41,0x54}, "Combat_ResolveHit" },
    { PVP_RVA_HitTask_Register,       {0x4C,0x8B,0x05,0x71,0xB7,0xC5,0x00,0x4C,0x8B,0xD1}, "HitTask_RegisterChildTaskInChannels" },
    { PVP_RVA_Action_TriggerAttacker, {0x48,0x89,0x6C,0x24,0x10,0x48,0x89,0x74,0x24,0x20}, "Action_TriggerAttacker" },
    { PVP_RVA_DamageNumber_Spawn,     {0x85,0xD2,0x0F,0x84,0x1A,0x03,0x00,0x00,0x53,0x55}, "DamageNumber_Spawn" },
    { PVP_RVA_Player_CheckStatusFlag, {0x40,0x53,0x48,0x83,0xEC,0x20,0x8B,0xDA,0x48,0x85}, "Player_CheckStatusFlag" },
    { PVP_RVA_Sfx_PlayAtWorldPos,     {0x48,0x89,0x5C,0x24,0x10,0x48,0x89,0x6C,0x24,0x18}, "Sfx_PlayAtWorldPos" },
};

/* the 17 bytes at the pair-call site and what replaces them */
static const uint8_t s_siteOld[17] = {
    0x48,0x8B,0x83,0x98,0x00,0x00,0x00,   /* mov  rax, [rbx+98h]   attacker volume's handler */
    0x48,0x85,0xC0,                       /* test rax, rax */
    0x74,0x0D,                            /* jz   +0D (-> +0x2440D5) */
    0x48,0x8B,0xCB,                       /* mov  rcx, rbx */
    0xFF,0xD0                             /* call rax */
};
/* mov rcx,rbx ; mov rdx,rdi ; call rel32 <thunk -> pvp_pair_cb> ; nop6.  rdi = target volume
 * (copied from rdx at +0x24403A). A NULL handler returns 0, which takes the same path as the jz. */

/* ---------------------------------------------------------------- struct offsets */
/* hit volume / AttackInfo (448 bytes) */
#define HV_SERIAL      0x04
#define HV_CHANNEL     0x8A   /* u8 channel bit */
#define HV_TESTMASK    0x8B   /* u8 channels tested as attacker */
#define HV_FLAGS       0x8C   /* u32: 1 collidable, 2 inactive, 0x40000000 done this frame */
#define HS_SAVED_B     72     /* g_hitTaskScratchState +72: the target volume's +0x8C as the pair dispatcher found it */
#define HV_OWNER       0x90
#define HV_CB_ATTACKER 0x98   /* called as (self, other) when self is the attacker */
#define HV_X           0xB0   /* i16 whole units */
#define HV_Y           0xB2
#define HV_Z           0xB4
#define HV_OFS_X       0x150  /* i16 body offset added to the actor position (Actor_PostTick...) */
#define HV_OFS_Y       0x152
#define AI_KB_X        0x130  /* +304 */
#define AI_KB_SPEED    0x134  /* +308 */
#define AI_LAUNCH      0x138  /* +312 */
#define AI_LAUNCH_ADD  0x13C  /* +316 */
#define AI_FLAGS       0x140  /* +320 */
#define AI_BASE        0x144  /* +324 */
#define AI_MULT        0x148  /* +328 */
#define AI_KB_STRENGTH 0x14C  /* +332 i16 */
#define AI_HUNGER      0x14E  /* +334 */
#define AI_PROC        0x154  /* +340 u16[7] */
#define AI_HP_DRAIN    0x162  /* +354 */
#define VOL_BYTES      0x1C0

/* Actor_t (600 bytes) */
#define A_TASK         0x000
#define A_FLAGS        0x010  /* status_equip_flags: 1 player, 8 human, 0x100 projectile */
#define A_NODE         0x018
#define A_HITSTOP      0x030  /* u16 +48 / +50 hit-stop words */
#define A_Z            0x050
#define A_X            0x058
#define A_Y            0x05C
#define A_BODY_VOL     0x0E8
#define A_ATTACK_VOL   0x0F0
#define A_STATS        0x130
#define A_LAST_ATTACKER 0x120 /* +288, written by Combat_ResolveHit */
#define A_THROWER      0x108  /* +264: a thrown item's or map object's carrier / thrower */
#define A_CONTROL      0x238  /* 0x20 = untouchable, 0x40000000 dying */
#define A_MISC         0x23C  /* 0x10000 = damage boost (Combat_ComputeDamage step 12) */
#define ACTOR_BYTES    600
/* PlayerStats_t (608 bytes) */
#define S_HP           0
#define S_CRIT         72     /* crit_chance_q12 */
#define S_ACCESSORY    408    /* EquipItemStats_t* : Player_CheckStatusFlag reads its +8 special_bits */
#define STATS_BYTES    608
/* Task_t */
#define T_FLAGS        0x20   /* 0x100 kill */
#define T_POOL         0x18   /* -> pool: +112 / +116 pause words */
#define T_PARENT       0x58
#define T_WORK         0xB0

#define CH_PVP         0x80   /* channel 7 */
#define GSF_FADE_      0x8000000u
#define GSF_ARRIVING_  0x800000u
#define GSF_NOT_GAME   0x401000u
#define SE_ATTACK_01   0x1002279u   /* the "player was hit" sound Combat_PlayHitSfx... uses */

#define AT(T, p, off) (*(T *)((uint8_t *)(p) + (off)))

typedef int16_t (__fastcall *PairFn)(void *a, void *b);
typedef int64_t (__fastcall *ResolveFn)(void *atk, void *target);
typedef void    (__fastcall *RegisterFn)(void *vol);
typedef int64_t (__fastcall *TriggerFn)(void *task, uint16_t kind, void *payload);
typedef void    (__fastcall *DmgNumFn)(void *actor, int value, int x, int y, char kind, char a6, uint8_t a7);
typedef uint32_t(__fastcall *CheckFlagFn)(void *actor, uint32_t mask);
typedef void   *(__fastcall *SfxFn)(uint32_t id, int x, int y, float vol);

/* ---------------------------------------------------------------- state */
#define OUT_Q   16
#define IN_Q    16
#define RES_Q   16
#define IN_TIMEOUT 90          /* ticks an incoming hit may wait for a puppet / an unpaused game */
#define MAX_REG 4

typedef struct { PvpHit h; int attacker; uint32_t t; } InHit;

static int       s_ok, s_on;
static int       s_throw;        /* OPT_THROW_ITEMS: thrown items reach the puppets, whatever s_on (friendly fire) says */
static PvpHit    s_out[OUT_Q];  static int s_outHead, s_outN;
static InHit     s_in[IN_Q];    static int s_inHead, s_inN;
static PvpResult s_res[RES_Q];  static int s_resHead, s_resN;
static uint8_t  *s_reg[MAX_REG];             /* puppet volumes registered for the coming HitTask_Tick */
static int       s_nreg;
static __declspec(align(16)) uint8_t s_atk[VOL_BYTES];   /* victim side: the reconstructed AttackInfo */
static __declspec(align(16)) uint8_t s_acc[272];         /* victim side: attacker's accessory stand-in */
static uint32_t  s_serial = 0x50565000;

static uint8_t *local_actor(void) { return RF4V(uint8_t *, PVP_RVA_g_playerActor); }
static uint32_t gsf(void)         { return RF4V(uint32_t, PVP_RVA_g_globalGameStateFlags); }
static int field_ok(void)
{
    return local_actor() && RF4V(void *, PVP_RVA_g_currentMapTask)
        && !(gsf() & (GSF_ARRIVING_ | GSF_NOT_GAME | GSF_FADE_))
        && !RF4V(void *, PVP_RVA_g_currentScene);
}
static int actor_paused(uint8_t *a)
{
    uint8_t *task = AT(uint8_t *, a, A_TASK), *pool = task ? AT(uint8_t *, task, T_POOL) : NULL;
    return !pool || AT(uint32_t, pool, 112) || AT(uint32_t, pool, 116);
}
static int task_dying(uint8_t *a)
{
    uint8_t *task = AT(uint8_t *, a, A_TASK);
    return !task || (AT(uint32_t, task, T_FLAGS) & 0x100);
}

/* the actor that owns an attack: a projectile/spell (flag 0x100) resolves to its parent task's
 * actor, twice, as Combat_ResolveHit does (+0xA2A50, friendly-fire filter) */
static uint8_t *resolve_owner(uint8_t *a, int *projectile)
{
    int i;
    *projectile = 0;
    /* a spell whose caster is already gone can leave a stale task pointer behind (crash at the
     * task's +0x58 read, 2026-10-20): such an attack has no owner */
    __try {
        for (i = 0; i < 2 && a && (AT(uint32_t, a, A_FLAGS) & 0x100); i++) {
            uint8_t *task = AT(uint8_t *, a, A_TASK), *parent = task ? AT(uint8_t *, task, T_PARENT) : NULL;
            *projectile = 1;
            a = parent ? AT(uint8_t *, parent, T_WORK) : NULL;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { a = NULL; }
    return a;
}

/* ---------------------------------------------------------------- attacker side */

static void push_out(const PvpHit *h)
{
    if (s_outN == OUT_Q) { s_outHead = (s_outHead + 1) % OUT_Q; s_outN--; }   /* drop the oldest */
    s_out[(s_outHead + s_outN) % OUT_Q] = *h;
    s_outN++;
}

/* ---------------------------------------------------------------- thrown crates and theatre furniture
 * A carriable map object (crate char 143, theatre table / chair 1064..1066: +0x10 0x2000000, and 0x2000
 * from Map_SpawnEntityByCategoryAndIdx +0x13FB1C) thrown by the player gets its own attack volume in
 * Item_ApplyThrowVelocity (+0xEA960, the 0x2010 branch at +0xEABAA: AttackInfo_AllocOrInitForActor
 * +0xA1E80, owner = the object, handler Combat_ResolveHit), base 60 + 2 x the thrower's stats +0x10
 * (+0xEAC1C; plus skills[35].level x archive 14818 +0x5A8 >> 12 for a player, +0xEAC66), knockback
 * strength 8, element flags 0, and the thrower's weapon channel and test mask (+0xEADEC..). So in flight
 * it hits a monster as itself: Combat_ResolveHit(object's volume, monster body), whose owner-dependent
 * parts read the object (no crit: its stats +72 stay 0 from Actor_InitStats; no accessory bits; no damage
 * boost). The first hit counts (0x408), and Projectile_TickPhysicsAndLanding (+0xEB040, the +0x8C bit-8
 * test at +0xEB4BB) breaks it at once. An f9 crate (0x1000000) gets the water-floating state there
 * instead of damage (+0xA371F). With friendly fire on, the copied mask holds slot 0's ch7, so the object
 * meets the puppets too: that pair is a friendly-fire hit like a weapon's, the hit sent from the
 * object's own volume and owner-dependent parts (pvp_crate.h decides; one per flight and player). */
static PcrSeen s_crateSeen;

/* local attack volume `a` touched puppet volume `b` (inside HitTask_Tick) */
static void on_puppet_hit(uint8_t *a, uint8_t *b)
{
    uint8_t *me = local_actor(), *src = AT(uint8_t *, a, HV_OWNER), *owner, *puppet = AT(uint8_t *, b, HV_OWNER);
    uint8_t *stats, *who;
    int proj, victim, i, crate = PCR_NOT;
    PvpHit h;
    int payload[28];

    owner = resolve_owner(src, &proj);
    if (!me || !puppet) return;
    if (owner != me && src)   /* not slot 0's own attack: a map object it threw? */
        crate = pcr_classify(AT(uint32_t, src, A_FLAGS), AT(uint8_t *, src, A_THROWER) == me);
    if (owner != me && crate == PCR_NOT) return;            /* only slot 0's own attacks and throws */
    victim = puppet_player_of(puppet);
    if (victim < 1) return;
    if (crate && !pcr_first(&s_crateSeen, AT(uint32_t, a, HV_SERIAL), victim)) return;   /* once per flight */
    if (crate == PCR_NO_DAMAGE) {   /* Combat_ResolveHit floats an f9 crate away, no damage (+0xA371F) */
        mp_log("pvp: thrown crate (char %d, f9) met player %d: no damage, as on a monster", AT(int32_t, src, 0x08), victim);
        return;
    }
    if (AT(int32_t, a, AI_BASE) == 0) return;   /* Combat_ComputeDamage returns 0 for base 0 (negative = heal) */

    /* the actor Combat_ResolveHit / Combat_ComputeDamage read for the attacker's own parts (crit, accessory
     * bits, damage boost): slot 0, or the thrown object itself */
    who = crate ? src : me;
    memset(&h, 0, sizeof h);
    h.victim = (uint8_t)victim;
    h.version = PVP_VER;
    h.room = RF4V(uint16_t, PVP_RVA_g_currentRoomId);
    h.flags = (uint16_t)((proj ? PVPF_PROJECTILE : 0) | ((AT(uint32_t, who, A_MISC) & 0x10000) ? PVPF_OWNER_BOOST : 0));
    stats = AT(uint8_t *, who, A_STATS);
    /* Combat_ResolveHit takes the crit chance from the attack's actor: a projectile has no stats -> no crit */
    if (stats && !proj) { int32_t c = AT(int32_t, stats, S_CRIT); h.crit_q12 = (uint16_t)(c < 0 ? 0 : c > 0xFFFF ? 0xFFFF : c); }
    h.att_x = AT(int32_t, me, A_X);
    h.att_y = AT(int32_t, me, A_Y);
    h.anchor_x = AT(int16_t, a, HV_X);
    h.anchor_y = AT(int16_t, a, HV_Y);
    h.atk_flags = AT(uint32_t, a, AI_FLAGS);
    h.base_atk = AT(int32_t, a, AI_BASE);
    /* Combat_ComputeDamage step 5 raises a non-projectile fire attack by 4352/4096. The victim side
     * replays every hit as non-projectile (the owner is the attacker's puppet), so undo it here. */
    if (proj && (h.atk_flags & 1)) h.base_atk = (int32_t)(((int64_t)h.base_atk * 4096 + 2176) / 4352);
    h.mult_q12 = AT(int32_t, a, AI_MULT);
    h.kb_x = AT(int32_t, a, AI_KB_X);
    h.kb_speed = AT(int32_t, a, AI_KB_SPEED);
    h.launch = AT(int32_t, a, AI_LAUNCH);
    h.launch_add = AT(int32_t, a, AI_LAUNCH_ADD);
    h.kb_strength = AT(int16_t, a, AI_KB_STRENGTH);
    h.hunger = AT(uint16_t, a, AI_HUNGER);
    for (i = 0; i < 7; i++) h.proc[i] = AT(uint16_t, a, AI_PROC + 2 * i);
    h.hp_drain = AT(uint16_t, a, AI_HP_DRAIN);
    h.acc_bits = ((CheckFlagFn)RF4(PVP_RVA_Player_CheckStatusFlag))(who, 0xFFFFFFFFu);   /* 0 for an object */
    h.serial = AT(uint32_t, a, HV_SERIAL);
    push_out(&h);

    /* local feedback only: hit-stop on the attacking actor (as Combat_ResolveHit), spark, flash, sound */
    if (src) { AT(uint16_t, src, A_HITSTOP) = 5; AT(uint16_t, src, A_HITSTOP + 2) = 5; }
    memset(payload, 0, sizeof payload);
    payload[0] = ((h.anchor_x + AT(int16_t, b, HV_X)) << 11) & 0xFFFFF000;
    payload[1] = ((h.anchor_y + AT(int16_t, b, HV_Y)) << 11) & 0xFFFFF000;
    payload[17] = (int)(h.atk_flags & 0x7F);
    if (AT(void *, puppet, A_TASK)) {
        ((TriggerFn)RF4(PVP_RVA_Action_TriggerAttacker))(AT(void *, puppet, A_TASK), 2, payload);
        ((TriggerFn)RF4(PVP_RVA_Action_TriggerAttacker))(AT(void *, puppet, A_TASK), 3, payload);
    }
    ((SfxFn)RF4(PVP_RVA_Sfx_PlayAtWorldPos))(SE_ATTACK_01, AT(int32_t, puppet, A_X), AT(int32_t, puppet, A_Y), 1.0f);
    mp_log("pvp: hit puppet of player %d (base %d, flags %X, %s, serial %X)",
           victim, h.base_atk, h.atk_flags, crate ? "thrown object" : proj ? "projectile" : "melee", h.serial);
    if (crate) mp_log("pvp: thrown object char %d hit player %d (base %d)", AT(int32_t, src, 0x08), victim, h.base_atk);
}

/* ---------------------------------------------------------------- thrown items (dishes, any item)
 * The player's throws (Item_ApplyThrowVelocity +0xEA960 at five call sites) are wrapped: an item this
 * player threw also tests channel 7, so it meets the puppets' bodies. When it touches one, the item
 * goes to that player (PVPF_ITEM with its 28-byte record and status word) and is spent here as the
 * game spends it on a player it hits (InventorySlot_ShiftAndDecChargesU5 for a multi-use record); the
 * pair counts as a hit, so the item ends its flight as on a real target. The victim's PC uses it on
 * its player as Combat_IsImmuneToHit's player branch does (+0xA4100: unless the player is busy,
 * Item_UseOnActor +0xB4150 -- food heals and buffs, harmful items hurt -- then the "caught it" voice
 * line). Items 1102/1103/1106/1107 (the prank path) are left out, as the game treats them apart. */
#define RVA_Item_ApplyThrowVelocity  0xEA960
#define RVA_Item_UseOnActor          0xB4150    /* (actor, item actor) -> 0 nothing, 1 / 2 used */
#define RVA_Player_PlayVoiceLine     0x16C6B0   /* Player_PlayVoiceLine_VariantRemapped(actor, id) */
#define RVA_InventorySlot_DecCharges 0x46170    /* (u16 *record, 1) */
#define RVA_Npc_IsBusy_pvp           0xA6AB0
static const uint32_t s_throwSites[] = { 0x172E3D, 0x172FD9, 0x178947, 0x178BF8, 0x178ECC };
#define A_ITEM_REC_PVP   380
#define A_ITEM_STATUS    180
typedef void (__fastcall *ThrowFn)(void *item, void *vel, char status20);
static uint8_t *s_lastItem; static uint32_t s_lastItemSerial;
static void push_result(int attacker, uint8_t flags, int damage, uint32_t serial);
static __declspec(align(16)) uint8_t s_fakeItem[608];   /* victim side: the stand-in item actor */
#define ITEM_IDS         0x454   /* item ids 0..0x453 (the item database; 1108 = "carrying a non-item") */
static int s_okBusy;             /* Npc_IsBusyOrInaccessible as expected (pvp_install) */
static const uint8_t s_sigBusy[10] = {0x48,0x8B,0x01,0x48,0x8B,0x48,0x38,0x48,0x8D,0x05};
/* Npc_IsBusyOrInaccessible(actor); without its expected bytes every actor counts as busy (no grab, no item) */
static int is_busy(void *a) { return !s_okBusy || ((char (__fastcall *)(void *))RF4(RVA_Npc_IsBusy_pvp))(a) != 0; }

/* Deadly bird mode (OPT_DEADLY_BIRDS): a bird this player throws (a map object, +0x10 = 0x2000, armed by
 * Item_ApplyThrowVelocity with AttackInfo_AllocOrInitForActor and Combat_ResolveHit, base 60 + 2 x the thrower's
 * stat) gets a base that reaches Combat_ComputeDamage's cap (+0x95A70 clamps one hit to 99999 at +0x9610E): the
 * game's own hit then faints a player or kills a monster. 150000 stays clear of 32-bit overflow in the damage
 * maths (Q12 multipliers). A hit on another player or a shared monster carries the base as it is (pvp.c, monsters.c). */
#define DEADLY_BIRD_BASE      150000
#define RVA_Bird_DrawCallback 0x147BA0   /* actor +0x48 of a bird map object (Critter_InitBirdOrDespawn +0x1474A0) */
static void __fastcall throw_hook(void *item, void *vel, char status20)
{
    uint8_t *it = (uint8_t *)item, *me = local_actor();
    ((ThrowFn)RF4(RVA_Item_ApplyThrowVelocity))(item, vel, status20);
    __try {
        if (it && me && options_get(OPT_DEADLY_BIRDS) && AT(uint8_t *, it, A_THROWER) == me
            && AT(void *, it, 0x48) == RF4(RVA_Bird_DrawCallback) && AT(uint8_t *, it, A_ATTACK_VOL)) {
            /* by colour (sprite actor +472 = 1262 + 0..3): blue sleep, brown paralysis, green poison, pink the
             * damage cap. A status is a sure proc: Combat_GetStatusProcMask (+0x961B0) rolls chance i (attack +340 + 2 i,
             * Q12, less the target's resistance) into status bit 1 << i: 0 poison, 2 paralysis, 3 sleep. Villagers
             * take none (the game skips NPC-flagged actors). Other players and shared monsters get the chances
             * with the hit (pvp.c, monsters.c). */
            static const char *const k_name[4] = { "blue: sleep", "brown: paralysis", "green: poison", "pink: the damage cap" };
            static const int k_proc[4] = { 3, 2, 0, -1 };
            uint8_t *v = AT(uint8_t *, it, A_ATTACK_VOL);
            int c = (int)AT(uint32_t, it, 472) - 1262;
            if (c < 0 || c > 3) c = 3;
            if (k_proc[c] < 0) AT(int32_t, v, AI_BASE) = DEADLY_BIRD_BASE;
            else AT(uint16_t, v, AI_PROC + 2 * k_proc[c]) = 0x7FFF;   /* signed Q12 (movsx at +0x96238): 0xFFFF would be -1, never */
            mp_log("pvp: deadly bird thrown (%s)", k_name[c]);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    __try { grounditems_on_throw(item); }   /* its flight is shown to the other players (any option) */
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    __try {
        if (s_ok && s_throw && it && me && (AT(uint32_t, it, A_FLAGS) & 0x10) && AT(uint8_t *, it, A_THROWER) == me) {
            uint8_t *v = AT(uint8_t *, it, A_ATTACK_VOL), *bv = AT(uint8_t *, it, A_BODY_VOL);
            if (v) AT(uint8_t, v, HV_TESTMASK) |= CH_PVP;
            if (bv) AT(uint8_t, bv, HV_TESTMASK) |= CH_PVP;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

/* ---------------------------------------------------------------- spells with their own masks
 * Spells copy the caster's AttackInfo masks into their attack volume (EffectTask_BindDescriptorAndApply
 * +0xED450), but two dispatch slots overwrite a volume's test mask after that bind, so slot 0's ch7 bit
 * was lost and they never met a puppet (g_magicEffectSpawnDispatchTable +0x4CDBA0, called through
 * MagicEffect_TriggerByDispatchIndex +0xED210):
 * - slot 166 (MagicEffect_Slot166_Archive1988 +0x124C90; effect kind 314, Effect_Kind314_Slot166
 *   +0x1249B0 calls it directly at +0x124BA7): a mine. Its body volume (+0xE8) is the contact trigger,
 *   test mask 5 (ch0 / ch2), whose handler (+0x124BE0) counts only the other side; a counted pair
 *   (+0x8C & 0x404) arms the explosion volume (+0xF0, the caster's copied masks) in its tick (+0x124F40).
 * - slot 192 (MagicEffect_Slot192 +0x12BAC0; kind 357, Effect_TriggerDisp192 +0x12BA50): a burst whose
 *   attack volume (+0xF0) is set to test 5 after the bind.
 * When the spell's owner (through the projectile parent chain) is slot 0 and friendly fire is on, that
 * volume also tests ch7, as every other spell of slot 0 does; nothing else changes (the game's channels
 * stay, so what they hit otherwise is the same). The two other slots with fixed masks need nothing:
 * slot 83 (+0x10E760, kind 451) fixes only its body volume (ch4, handler +0x10E5A0: a press that moves
 * bodies and always returns 1, never a hit), slot 90 (+0x114FF0, kinds 204..209) is a target player
 * weapons hit (tests ch1, MagicEffect_Slot90_OnHitScoreAndRicochet). */
#define RVA_MagicEffectSpawnDispatchTable 0x4CDBA0   /* g_magicEffectSpawnDispatchTable: 8 B per slot */
#define RVA_MagicEffect_Slot166           0x124C90
#define RVA_MagicEffect_Slot192           0x12BAC0
#define RVA_Slot166_DirectCall            0x124BA7   /* E8 in Effect_Kind314_Slot166 */
typedef int64_t (__fastcall *SpellSpawnFn)(void *work, void *payload);

static void spell_add_ch7(uint8_t *work, int volOff)
{
    __try {
        uint8_t *me = local_actor(), *v;
        int proj;
        if (!s_on || !work || !me || resolve_owner(work, &proj) != me) return;
        if ((v = AT(uint8_t *, work, volOff)) != NULL) AT(uint8_t, v, HV_TESTMASK) |= CH_PVP;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
static int64_t __fastcall spell166_hook(void *work, void *payload)
{
    int64_t r = ((SpellSpawnFn)RF4(RVA_MagicEffect_Slot166))(work, payload);
    spell_add_ch7((uint8_t *)work, A_BODY_VOL);      /* the trigger; the explosion volume has ch7 already */
    return r;
}
static int64_t __fastcall spell192_hook(void *work, void *payload)
{
    int64_t r = ((SpellSpawnFn)RF4(RVA_MagicEffect_Slot192))(work, payload);
    spell_add_ch7((uint8_t *)work, A_ATTACK_VOL);
    return r;
}
static void spells_install(void)
{
    static const struct { int slot; uint32_t rva; void *hook; } k[] = {
        { 166, RVA_MagicEffect_Slot166, (void *)spell166_hook },
        { 192, RVA_MagicEffect_Slot192, (void *)spell192_hook },
    };
    int i, n = 0;
    for (i = 0; i < 2; i++) {
        uint64_t expect = (uint64_t)(uintptr_t)RF4(k[i].rva), with = (uint64_t)(uintptr_t)k[i].hook;
        n += patch_bytes(RVA_MagicEffectSpawnDispatchTable + 8u * k[i].slot, (const uint8_t *)&expect,
                         (const uint8_t *)&with, 8, k[i].slot == 166 ? "spell slot 166 (pvp mask)" : "spell slot 192 (pvp mask)");
    }
    n += hook_call(RVA_Slot166_DirectCall, RVA_MagicEffect_Slot166, (void *)spell166_hook);
    if (n != 3) mp_log("pvp: %d/3 fixed-mask spell entries wrapped; the others do not hit players", n);
}

/* attacker: my thrown item a's owner touched puppet volume b. 1 = handled */
static int item_hit(uint8_t *a, uint8_t *b)
{
    uint8_t *it = AT(uint8_t *, a, HV_OWNER), *me = local_actor(), *puppet = AT(uint8_t *, b, HV_OWNER);
    uint16_t *rec;
    int victim;
    PvpHit h;
    if (!it || !me || !puppet || !(AT(uint32_t, it, A_FLAGS) & 0x10) || (AT(uint32_t, it, A_FLAGS) & 0x100)) return 0;
    if (AT(uint8_t *, it, A_THROWER) != me) return 0;
    rec = (uint16_t *)(it + A_ITEM_REC_PVP);
    if (!((uint16_t)((rec[0] & 0x7FF) - 1102) & 0xFFFA)) return 0;     /* the prank path */
    if (it == s_lastItem && AT(uint32_t, a, HV_SERIAL) == s_lastItemSerial) return 1;   /* its other volume, same frame */
    victim = puppet_player_of(puppet);
    if (victim < 1) return 0;
    s_lastItem = it; s_lastItemSerial = AT(uint32_t, a, HV_SERIAL);
    memset(&h, 0, sizeof h);
    h.victim = (uint8_t)victim;
    h.version = PVP_VER;
    h.room = RF4V(uint16_t, PVP_RVA_g_currentRoomId);
    h.flags = PVPF_ITEM;
    h.att_x = AT(int32_t, me, A_X);
    h.att_y = AT(int32_t, me, A_Y);
    memcpy(h.item, rec, sizeof h.item);
    h.item_status = AT(uint16_t, it, A_ITEM_STATUS);
    h.serial = ++s_serial;
    push_out(&h);
    ((SfxFn)RF4(PVP_RVA_Sfx_PlayAtWorldPos))(0x100224Bu, AT(int32_t, puppet, A_X), AT(int32_t, puppet, A_Y), 1.0f);
    /* Combat_IsImmuneToHit's player branch spends the item only when Item_UseOnActor used it, and
     * Item_UseOnActor uses an item only of category <= 14 (Item_ComputeEffectiveStats +0x422C0: the
     * rf3UseItemParam consumables) or 57 (its loot-bag branch): item database (*+0xE6EED0) +0x60,
     * 40 B per id, category at +4. Spent always, a thrown broadsword vanished (2026-10-21); now one
     * that does nothing to a player stays an item and falls, as it would on that player's PC. */
    {
        uint8_t *db = RF4V(uint8_t *, RVA_g_itemDatabase), *meta = db ? AT(uint8_t *, db, 0x60) : NULL;
        uint8_t cat = meta && (rec[0] & 0x7FF) < ITEM_IDS ? meta[(rec[0] & 0x7FF) * 40 + 4] : 0xFF;
        int usable = cat <= 14 || cat == 57;
        if (usable && rec[0] >= 0x800) ((void (__fastcall *)(uint16_t *, int))RF4(RVA_InventorySlot_DecCharges))(rec, 1);
        mp_log("pvp: threw item %u (category %u%s) at player %d", rec[0] & 0x7FF, cat, usable ? "" : ": not usable on a player, not spent", victim);
    }
    return 1;
}

/* ---------------------------------------------------------------- numbers for everyone
 * The game shows what a hit or an item did to the player (damage, HP/RP healed, ...) with
 * DamageNumber_Spawn calls on the PC whose player it is: the attacker or thrower and the others saw
 * nothing. While a friendly-fire hit (Combat_ResolveHit, apply_one) or a thrown item (Item_UseOnActor,
 * item_incoming) is applied to this player, those calls are recorded (value, kind, the two style
 * bytes, x/y relative to the player) and sent to every player, whose PC spawns the same numbers over
 * this player's puppet. */
static const uint32_t s_numSites[] = {   /* every E8 call of DamageNumber_Spawn (IDB 2026-10-21) */
    0xB469A, 0xB46F0, 0xB4746, 0xB479C, 0xB4901, 0xB49FD, 0xB4AA3, 0xB4B48, 0xB4BDE, 0xB4C80, 0xB4D22,   /* Item_UseOnActor */
    0xA2E01,    /* Combat_ResolveHit */
    0xA2314,    /* Combat_ApplyDamageAndEffects */
    0x1DA2E7,   /* Combat_SpawnImmuneHitFeedback */
    0xA09C8,    /* Actor_PostTickEnvironmentalAndStatusDamage */
    0xA5AE2,    /* Actor_TickStatusConditionDamageAndIcon (poison, cold) */
    0xB57DA,    /* DamageNumber_SpawnWithStyle */
    0x114ECA,   /* MagicEffect_Slot90_OnHitScoreAndRicochet */
    0x1DA154,   /* MagicProjectile_OnHitSpawnDamageNumberByRank */
    0x1DA9B5,   /* DefluffContest_OnHitCloudyAddDamageAndSpawnWoolies */
    0x1DABBC,   /* EatContest_ScoreEatenItem */
};
static PvpNumberCb s_numCb;
void pvp_set_number_cb(PvpNumberCb cb) { s_numCb = cb; }
static uint8_t   *s_numActor;            /* recording for this actor (item_incoming) */
static PvpNumbers s_numRec;              /* being recorded */
#define NUM_Q 8
static PvpNumbers s_numQ[NUM_Q];  static int s_numHead, s_numN;

static void __fastcall num_hook(void *actor, int value, int x, int y, char kind, char a6, uint8_t a7)
{
    if (s_numCb) __try { s_numCb(actor, value, x, y, kind, a6, a7); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (actor && actor == s_numActor && s_numRec.count < PVP_NUM_MAX) {
        PvpNumber *n = &s_numRec.n[s_numRec.count++];
        n->value = value;
        n->dx = x - AT(int32_t, actor, A_X);
        n->dy = y - AT(int32_t, actor, A_Y);
        n->kind = (uint8_t)kind; n->a6 = (uint8_t)a6; n->a7 = a7; n->pad = 0;
    }
    ((DmgNumFn)RF4(PVP_RVA_DamageNumber_Spawn))(actor, value, x, y, kind, a6, a7);
}

/* record the numbers spawned over `me` until num_end; num_end queues them for everyone (1 = some) */
static void num_begin(uint8_t *me) { memset(&s_numRec, 0, sizeof s_numRec); s_numActor = me; }
static int num_end(void)
{
    s_numActor = NULL;
    if (!s_numRec.count) return 0;
    if (s_numN == NUM_Q) { s_numHead = (s_numHead + 1) % NUM_Q; s_numN--; }
    s_numQ[(s_numHead + s_numN) % NUM_Q] = s_numRec;
    s_numN++;
    return 1;
}

/* partyheal: a heal another player's spell gave this player (companions.c heal_run) */
void pvp_numbers_begin(void *actor) { num_begin((uint8_t *)actor); }
int  pvp_numbers_end(void) { return num_end(); }

int pvp_take_numbers(PvpNumbers *out)
{
    if (!s_numN) return 0;
    *out = s_numQ[s_numHead];
    s_numHead = (s_numHead + 1) % NUM_Q;
    s_numN--;
    return 1;
}

void pvp_show_numbers(int slot, const PvpNumbers *nb)
{
    uint8_t *p = (uint8_t *)puppet_actor(slot);
    int i;
    if (!s_ok || !nb || !p || task_dying(p) || !field_ok()) {
        NG_LOG_LIMITED("pvp: %d number(s) for slot %d not shown (%s)", nb ? nb->count : 0, slot, !p ? "no puppet" : "not now");
        return;
    }
    NG_LOG_LIMITED("pvp: %d number(s) shown over slot %d (first %d, kind %u)", nb->count, slot, nb->count ? nb->n[0].value : 0, nb->count ? nb->n[0].kind : 0);
    for (i = 0; i < nb->count && i < PVP_NUM_MAX; i++) {
        const PvpNumber *n = &nb->n[i];
        /* DamageNumber_Spawn draws |value| as up to 8 digits (and negates a negative one): keep it in range */
        int32_t v = n->value > 99999999 ? 99999999 : n->value < -99999999 ? -99999999 : n->value;
        ((DmgNumFn)RF4(PVP_RVA_DamageNumber_Spawn))(p, v, AT(int32_t, p, A_X) + n->dx, AT(int32_t, p, A_Y) + n->dy,
                                                    (char)n->kind, (char)n->a6, n->a7);
    }
}

/* victim: an item another player threw at me */
static int item_incoming(const InHit *e, uint8_t *me, uint8_t *p)
{
    const PvpHit *h = &e->h;
    uint8_t *st = AT(uint8_t *, me, A_STATS);
    int32_t hp0 = st ? AT(int32_t, st, S_HP) : 0, hp1;
    int16_t used = 0;
    uint16_t id = (uint16_t)((h->item[0] | (h->item[1] << 8)) & 0x7FF);
    if (!id || id >= ITEM_IDS) {   /* Item_UseOnActor indexes the item tables by it: never a garbled id */
        push_result(e->attacker, PVPR_DROPPED, 0, h->serial);
        NG_LOG_LIMITED("pvp: player %d threw item %u at me: not an item id; ignored", e->attacker, id);
        return 1;
    }
    if (!is_busy(me)) {
        memset(s_fakeItem, 0, sizeof s_fakeItem);
        AT(uint32_t, s_fakeItem, A_FLAGS) = 0x10;
        AT(uint16_t, s_fakeItem, A_ITEM_STATUS) = h->item_status;
        memcpy(s_fakeItem + A_ITEM_REC_PVP, h->item, sizeof h->item);
        AT(uint8_t *, s_fakeItem, A_THROWER) = p;
        num_begin(me);
        used = ((int16_t (__fastcall *)(void *, void *))RF4(RVA_Item_UseOnActor))(me, s_fakeItem);
        num_end();
        if (used && !AT(uint32_t, me, 0x08))   /* the player character: its voice, as the game does */
            ((void (__fastcall *)(void *, uint32_t))RF4(RVA_Player_PlayVoiceLine))(me, used == 1 ? 16777563u : 16777671u);
    }
    hp1 = st ? AT(int32_t, st, S_HP) : 0;
    /* no damage in the result: the item's own numbers reach the thrower with everyone else's */
    push_result(e->attacker, used ? PVPR_APPLIED : PVPR_DROPPED, 0, h->serial);
    mp_log("pvp: player %d threw item %u at me: %s (HP %d -> %d)", e->attacker, id,
           used ? "used" : "nothing (busy or no effect)", hp0, hp1);
    return 1;
}

/* Replaces "call [a+98h]" in Hit_InvokePairHandlersAndRecordRecentHitId. a = attacker volume,
 * b = target volume. Returns what the handler returns (0 = hit counted). */
static PvpMonsterHitCb s_monCb;
void pvp_set_monster_hit_cb(PvpMonsterHitCb cb) { s_monCb = cb; }

/* ---------------------------------------------------------------- solid players
 * A villager or monster body volume (ch2, +0x98 = Actor_CollideAndPushPairApart +0xA1AC0, as
 * Widget_AllocWorkBufferAndInitMinimal +0xA19A0 sets every body up) pushes the player because the
 * player's body volume tests ch2 and its own handler is that push: it moves both owners' drift
 * accumulators (+0x7C / +0x80) half the overlap apart, and needs the other volume's +0x98 to be set.
 * A puppet's body is not registered by the game (puppet.c replaces the post-tick), so the player
 * walked through it. With the session option solid_players on, the puppet's ch7 volume (the same one
 * friendly fire uses) carries that handler and slot 0's body volume also tests ch7: the pair comes
 * here and runs the game's push. Slot 0's own body volume is pushed this way, and so are this PC's
 * companions and villagers (pairs_hook below gives their bodies ch7 for the pair pass); everything else
 * that tests ch7 is slot 0's attacks, spells and thrown items, which go to friendly fire. The puppet's drift is
 * put back at once, so the puppet never moves (its position is the stream's) and the player gives way
 * by the push's half every frame, as before a mirror (monsters.c). No push while this player is
 * carried (+0x110: a glove grab or Marionetta's carry holds it against its carrier). */
#define RVA_Actor_CollideAndPushPairApart 0xA1AC0
#define A_DRIFT_PVP      0x07C      /* i32 x, y push accumulators */
#define A_CARRIED_BY     0x110      /* +272: the actor carrying this one */
static const uint8_t s_sigPush[10] = {0x48,0x89,0x5C,0x24,0x18,0x48,0x89,0x7C,0x24,0x20};
static int s_okPush, s_solid;

/* a: a body volume whose own handler is the push (slot 0's, or one pairs_hook gave ch7); b: a puppet's */
/* The player number of a puppet body (slot k is player k, except this guest's own slot, which holds
 * the host): both PCs order a pair of players the same way. */
int mp_player_index(void);
static int puppet_player_number(void *puppet)
{
    int slot = puppet_player_of(puppet), me = mp_player_index();
    return slot == me ? 0 : slot;
}

/* Two players standing on the same spot: Actor_CollideAndPushPairApart has no direction to push in,
 * so it pushed both PCs' players the same way (to the left) and each followed the other's puppet for
 * good (2026-10-21). Within 2 units, this PC's player is nudged first, by player number (the lower one
 * to the left, the higher to the right: both PCs agree), and the push then separates them. */
#define SOLID_TIE_Q12 (2 << 12)
static void solid_tie_break(uint8_t *mine, uint8_t *puppet)
{
    int32_t dx = AT(int32_t, mine, A_X) - AT(int32_t, puppet, A_X), dy = AT(int32_t, mine, A_Y) - AT(int32_t, puppet, A_Y);
    if (dx <= -SOLID_TIE_Q12 || dx >= SOLID_TIE_Q12 || dy <= -SOLID_TIE_Q12 || dy >= SOLID_TIE_Q12) return;
    AT(int32_t, mine, A_X) += mp_player_index() < puppet_player_number(puppet) ? -SOLID_TIE_Q12 : SOLID_TIE_Q12;
}

static int16_t solid_push(uint8_t *a, uint8_t *b)
{
    uint8_t *owner = AT(uint8_t *, a, HV_OWNER), *puppet = AT(uint8_t *, b, HV_OWNER);
    uint8_t drift[8];
    int16_t r;
    if (!puppet || !owner || AT(uint8_t *, owner, A_CARRIED_BY)) return 1;
    if (owner == local_actor()) solid_tie_break(owner, puppet);
    memcpy(drift, puppet + A_DRIFT_PVP, sizeof drift);
    r = ((PairFn)RF4(RVA_Actor_CollideAndPushPairApart))(a, b);
    memcpy(puppet + A_DRIFT_PVP, drift, sizeof drift);   /* a push never moves a puppet */
    return r;                                            /* 1: not a hit, nothing recorded */
}

/* ---------------------------------------------------------------- the pool just before the pairs
 * HitTask_Tick (+0x243260) sorts the frame's pool by channel (Renderer_SortDrawListsAndBuildPrefixSum
 * +0x243110) and then calls HitTask_Tick_IterateAllChannelPairs (+0x243380, E8 at +0x24328F), which is
 * wrapped here. At that point every volume in the pool (g_hitTaskScratchState +0, u16 count +0x30) was
 * registered this frame, so it is alive. HitTask_IteratePairsAndDispatchCollisionWithDedup (+0x243440)
 * tests each attacker's own +0x8B against the target channel, and HitTask_RegisterChildTaskInChannels
 * (+0x243000) ORs every registered test mask into the per-channel byte at scratch +40 + channel (zeroed
 * again at the end of HitTask_Tick), which gates the channel pair.
 * - Stale ch7: with friendly fire off, every ch7 test bit is cleared from the pool (except slot 0's
 *   body while solid_players is on). A spell copies the caster's masks when it is cast
 *   (EffectTask_BindDescriptorAndApply +0xED450), so one cast while friendly fire was on kept ch7 after
 *   it was turned off (homing toward puppets, `Combat_FindNearestEnemyTo` +0x138720, and a counted
 *   pair on a puppet); thrown items (throw_hook) likewise. Cleared for good: the bit is the mod's.
 * - Others are solid (solid_players): the body volumes of everyone else this PC simulates -- party
 *   companions (body ch0, Companion_FinalizeInPartyAllocStatsAndGauge +0x15AFD8) and villagers (ch2) --
 *   whose own handler is the push (Actor_CollideAndPushPairApart) get ch7 in their test mask for the
 *   pair pass only (put back right after it, so nothing outside HitTask_Tick ever sees it), and their
 *   channel's gate byte gets ch7. The pair comes to pvp_pair_cb, which runs solid_push: the other body
 *   gives way, the puppet's drift is put back. Field monsters (status 4 with a ch2 body) are left out:
 *   on the room's authority monsters.c already pushes tracked monsters against its ch0 hurt volume of
 *   each puppet, and a mirror monster discards its drift. Items, projectiles and puppets are left out. */
#define RVA_HitTask_IterateAllChannelPairs 0x243380
#define RVA_IteratePairsCallSite           0x24328F   /* E8 in HitTask_Tick, after the channel sort */
#define HS_GATE_PVP      40       /* scratch +40 + channel index: test masks of that channel's volumes */
#define SOLID_MAX        48
static int      s_okPairs;
static uint8_t *s_solidVol[SOLID_MAX];       /* body volumes given ch7 for this frame's pair pass */
static int      s_nSolid;

static int is_solid_other(const uint8_t *v)
{
    int i;
    for (i = 0; i < s_nSolid; i++) if (s_solidVol[i] == v) return 1;
    return 0;
}

static void pool_prepare(uint8_t *hs)
{
    uint8_t **pool = AT(uint8_t **, hs, 0), *me = local_actor(), *myBody, *v, *o;
    uint16_t n = AT(uint16_t, hs, 0x30);
    void *push = RF4(RVA_Actor_CollideAndPushPairApart);
    int i, c, others = s_solid && s_nreg > 0 && field_ok();
    if (!pool) return;
    myBody = me ? AT(uint8_t *, me, A_BODY_VOL) : NULL;
    for (i = 0; i < n && i < 256; i++) {
        uint8_t ch;
        if (!(v = pool[i]) || (ch = AT(uint8_t, v, HV_CHANNEL)) == CH_PVP) continue;
        if (!s_on && (AT(uint8_t, v, HV_TESTMASK) & CH_PVP) && !(v == myBody && s_solid) && !is_solid_other(v)
            && !(s_throw && (o = AT(uint8_t *, v, HV_OWNER)) != NULL && (AT(uint32_t, o, A_FLAGS) & 0x10)))   /* a thrown item */
            AT(uint8_t, v, HV_TESTMASK) &= (uint8_t)~CH_PVP;
        if (!others || v == myBody || (AT(uint8_t, v, HV_TESTMASK) & CH_PVP) || s_nSolid >= SOLID_MAX) continue;
        if (AT(void *, v, HV_CB_ATTACKER) != push || !(o = AT(uint8_t *, v, HV_OWNER)) || AT(uint8_t *, o, A_BODY_VOL) != v) continue;
        if ((AT(uint32_t, o, A_FLAGS) & 0x111) || ((AT(uint32_t, o, A_FLAGS) & 4) && ch == 0x04) || puppet_player_of(o)) continue;
        AT(uint8_t, v, HV_TESTMASK) |= CH_PVP;
        for (c = 0; c < 8; c++) if (ch & (1u << c)) AT(uint8_t, hs, HS_GATE_PVP + c) |= CH_PVP;
        s_solidVol[s_nSolid++] = v;
    }
}

static void __fastcall pairs_hook(void)
{
    uint8_t *hs = RF4V(uint8_t *, PVP_RVA_g_hitTaskScratchState);
    int i;
    s_nSolid = 0;
    if (s_ok && hs) __try { pool_prepare(hs); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    ((void (__fastcall *)(void))RF4(RVA_HitTask_IterateAllChannelPairs))();
    for (i = 0; i < s_nSolid; i++) AT(uint8_t, s_solidVol[i], HV_TESTMASK) &= (uint8_t)~CH_PVP;   /* the game's mask again */
    s_nSolid = 0;
}

static int16_t __fastcall pvp_pair_cb(uint8_t *a, uint8_t *b)
{
    PairFn fn;
    {   /* a companion puppet's or a player puppet's replayed effect: never a hit here (companions.c) */
        int cf = companions_pair_filter(a, b);
        if (cf == 2) {
            /* a player's replayed spell meets a field monster or remote player: counted without the handler, so the game gives the
             * effect's volume "connected" (0x408, HitTask_IteratePairsAndDispatchCollisionWithDedup +0x243440) and it
             * bursts or stops as on the caster's PC; the target's +0x8C gets back what it had before the pair
             * (Hit_InvokePairHandlersAndRecordRecentHitId +0x244010 saved it at scratch +72 and ORed 0x804 in), so
             * only the recent-hit ring remembers it. The monster's hit is the caster's (monsters.c). */
            uint8_t *hs = RF4V(uint8_t *, PVP_RVA_g_hitTaskScratchState);
            if (hs) AT(uint32_t, b, HV_FLAGS) = AT(uint32_t, hs, HS_SAVED_B);
            return 0;
        }
        if (cf) return 1;
    }
    /* channel 7 is only ever set by register_puppet_volume, so this is a puppet body. Matching on
     * the channel (not on this tick's list) also covers a stale pool entry left from a tick in which
     * HitTask_Tick did not run, even after PvP was switched off: Combat_ResolveHit never sees a puppet. */
    if (AT(uint8_t, b, HV_CHANNEL) == CH_PVP) {
        uint8_t *me = local_actor();
        if (me && a == AT(uint8_t *, me, A_BODY_VOL))   /* slot 0's body: solid players, never a hit */
            return s_solid ? solid_push(a, b) : 1;
        if (is_solid_other(a)) return s_solid ? solid_push(a, b) : 1;   /* a companion's or villager's body */
        if (s_throw && item_hit(a, b)) return 0;   /* a thrown item: its own option (OPT_THROW_ITEMS) */
        if (!s_on) {    /* a leftover ch7 bit (pairs_hook missed it): never a hit, and not again */
            AT(uint8_t, a, HV_TESTMASK) &= (uint8_t)~CH_PVP;
            return 1;
        }
        on_puppet_hit(a, b);
        return 0;       /* counted: the target's ring records this hit window, the attacker gets 0x408 */
    }
    if (s_monCb) {      /* shared monsters (monsters.c): 0 not a shared-monster pair, 1 counted, 2 rejected */
        int r = s_monCb(a, b);
        if (r) return (int16_t)(r == 1 ? 0 : 1);
    }
    fn = AT(PairFn, a, HV_CB_ATTACKER);
    return fn ? fn(a, b) : 0;
}

/* Put the puppet's body volume into channel 7 for this frame's HitTask_Tick (friendly fire, solid players). */
static void register_puppet_volume(uint8_t *puppet)
{
    uint8_t *vol = AT(uint8_t *, puppet, A_BODY_VOL), *node = AT(uint8_t *, puppet, A_NODE);
    uint8_t *hs = RF4V(uint8_t *, PVP_RVA_g_hitTaskScratchState);
    uint16_t n;
    int i;
    if (!vol || !hs || s_nreg >= MAX_REG) return;
    if (task_dying(puppet) || (AT(uint32_t, puppet, A_CONTROL) & 0x40000020)) return;
    if (node && (AT(uint32_t, node, 8) & 1)) return;                 /* hidden (scene here, or sender hidden) */
    AT(uint8_t, vol, HV_CHANNEL) = CH_PVP;
    AT(uint8_t, vol, HV_TESTMASK) = 0;                               /* never an attacker */
    AT(uint8_t *, vol, HV_OWNER) = puppet;
    /* never called (it tests nothing); Actor_CollideAndPushPairApart pushes only against a volume
     * whose +0x98 is set */
    AT(void *, vol, HV_CB_ATTACKER) = s_solid ? RF4(RVA_Actor_CollideAndPushPairApart) : NULL;
    AT(void *, vol, HV_CB_ATTACKER + 8) = NULL;                      /* +0xA0 target-side handler */
    AT(uint32_t, vol, HV_FLAGS) = (AT(uint32_t, vol, HV_FLAGS) | 1) & ~0x40000002u;
    /* what Actor_PostTickEnvironmentalAndStatusDamage (+0xA0A02..) does for the body volumes */
    AT(int16_t, vol, HV_X) = (int16_t)(AT(int16_t, vol, HV_OFS_X) + (AT(int32_t, puppet, A_X) >> 12));
    AT(int16_t, vol, HV_Y) = (int16_t)(AT(int16_t, vol, HV_OFS_Y) + (AT(int32_t, puppet, A_Y) >> 12));
    AT(int16_t, vol, HV_Z) = 0;
    s_reg[s_nreg++] = vol;
    /* never twice in the pool: if HitTask_Tick did not run since the last tick the pool still holds
     * it, and re-adding every tick would fill the 256-entry pool */
    n = AT(uint16_t, hs, 0x30);
    for (i = 0; i < n; i++) if (AT(uint8_t **, hs, 0)[i] == vol) return;
    ((RegisterFn)RF4(PVP_RVA_HitTask_Register))(vol);
}

/* ---------------------------------------------------------------- victim side */

static void push_result(int attacker, uint8_t flags, int damage, uint32_t serial)
{
    PvpResult *r;
    if (s_resN == RES_Q) { s_resHead = (s_resHead + 1) % RES_Q; s_resN--; }
    r = &s_res[(s_resHead + s_resN) % RES_Q];
    memset(r, 0, sizeof *r);
    r->attacker = (uint8_t)attacker;
    r->flags = flags;
    r->damage = damage;
    r->serial = serial;
    s_resN++;
}

#include "pvp_grab.inc"

/* Returns 1 when the entry is finished (applied or dropped), 0 to keep waiting. */
static int apply_one(const InHit *e)
{
    const PvpHit *h = &e->h;
    uint8_t *me = local_actor(), *mystats, *body, *p, *pstats;
    uint8_t snapA[ACTOR_BYTES], snapS[STATS_BYTES];
    void *myLastAttacker;
    int32_t hp0, hp1, dx, dy;
    int64_t rc;
    int i, shared;

    if (!((h->flags & PVPF_ITEM) ? s_throw : s_on) || h->version != PVP_VER) { push_result(e->attacker, PVPR_DROPPED, 0, h->serial); return 1; }
    if (!field_ok() || actor_paused(me)) return 0;                   /* menu/fade/scene here: wait */
    if (h->room != RF4V(uint16_t, PVP_RVA_g_currentRoomId)) { push_result(e->attacker, PVPR_DROPPED, 0, h->serial); return 1; }
    mystats = AT(uint8_t *, me, A_STATS);
    body = AT(uint8_t *, me, A_BODY_VOL);
    p = (uint8_t *)puppet_actor(e->attacker);
    if (!mystats || !body || !p || task_dying(p)) return 0;          /* attacker's puppet not here (yet) */
    dx = (h->att_x - AT(int32_t, me, A_X)) >> 12;
    dy = (h->att_y - AT(int32_t, me, A_Y)) >> 12;
    if (dx < -400 || dx > 400 || dy < -400 || dy > 400) {           /* stale / warped: not a real hit */
        push_result(e->attacker, PVPR_DROPPED, 0, h->serial);
        return 1;
    }
    if (h->flags & (PVPF_GRAB | PVPF_THROW)) return grab_incoming(e, me, p);
    if (h->flags & PVPF_ITEM) return item_incoming(e, me, p);

    /* AttackInfo as Attack_PopulateAttackInfoFromWeaponAndStatus / Combat_FillAttackInfoFromEffectKind
     * leave it, owned by the attacker's puppet */
    memset(s_atk, 0, sizeof s_atk);
    AT(uint16_t, s_atk, 0) = 1;                                      /* shape 1 (unused by the resolver) */
    AT(uint32_t, s_atk, HV_SERIAL) = ++s_serial;
    memset(s_atk + 8, 0xFF, 0x80);
    AT(uint32_t, s_atk, HV_FLAGS) = 0x201;
    AT(uint8_t *, s_atk, HV_OWNER) = p;
    AT(void *, s_atk, HV_CB_ATTACKER) = RF4(PVP_RVA_Combat_ResolveHit);
    AT(int16_t, s_atk, HV_X) = h->anchor_x;
    AT(int16_t, s_atk, HV_Y) = h->anchor_y;
    AT(int32_t, s_atk, AI_KB_X) = h->kb_x;
    AT(int32_t, s_atk, AI_KB_SPEED) = h->kb_speed;
    AT(int32_t, s_atk, AI_LAUNCH) = h->launch;
    AT(int32_t, s_atk, AI_LAUNCH_ADD) = h->launch_add;
    AT(uint32_t, s_atk, AI_FLAGS) = h->atk_flags;
    AT(int32_t, s_atk, AI_BASE) = h->base_atk;
    AT(int32_t, s_atk, AI_MULT) = h->mult_q12;
    AT(int16_t, s_atk, AI_KB_STRENGTH) = h->kb_strength;
    AT(uint16_t, s_atk, AI_HUNGER) = h->hunger;
    for (i = 0; i < 7; i++) AT(uint16_t, s_atk, AI_PROC + 2 * i) = h->proc[i];
    AT(uint16_t, s_atk, AI_HP_DRAIN) = h->hp_drain;

    /* dress the puppet as the attacker for the duration of the call; everything is restored */
    pstats = AT(uint8_t *, p, A_STATS);
    memcpy(snapA, p, sizeof snapA);
    if (pstats) memcpy(snapS, pstats, sizeof snapS);
    myLastAttacker = AT(void *, me, A_LAST_ATTACKER);
    AT(uint32_t, p, A_FLAGS) = 8;            /* human, not "player" (no XP awards / attacker-side status
                                                entries / player-only branches), not projectile/item */
    AT(uint32_t, p, A_CONTROL) &= ~0x40000020u;
    if (h->flags & PVPF_OWNER_BOOST) AT(uint32_t, p, A_MISC) |= 0x10000; else AT(uint32_t, p, A_MISC) &= ~0x10000u;
    AT(int32_t, p, A_Z) = 0;                 /* Combat_ResolveHit refuses attackers above -180224 */
    if (pstats) {
        memset(s_acc, 0, sizeof s_acc);
        AT(uint32_t, s_acc, 8) = h->acc_bits;    /* EquipItemStats_t.special_bits */
        AT(int32_t, pstats, S_CRIT) = h->crit_q12;
        AT(void *, pstats, S_ACCESSORY) = s_acc;
    }
    hp0 = AT(int32_t, mystats, S_HP);
    num_begin(me);
    rc = ((ResolveFn)RF4(PVP_RVA_Combat_ResolveHit))(s_atk, body);
    shared = num_end();
    hp1 = AT(int32_t, mystats, S_HP);
    memcpy(p, snapA, sizeof snapA);
    if (pstats) memcpy(pstats, snapS, sizeof snapS);
    AT(void *, me, A_LAST_ATTACKER) = myLastAttacker;   /* no pointer to a puppet left in slot 0 */

    /* the numbers went to everyone: no second one from the result on the attacker's PC */
    push_result(e->attacker, (uint8_t)(PVPR_APPLIED | (hp1 <= 0 ? PVPR_KO : 0)), shared ? 0 : hp0 - hp1, h->serial);
    mp_log("pvp: hit from player %d: %s, HP %d -> %d (base %d, flags %X)",
           e->attacker, rc ? "rejected by Combat_ResolveHit" : "applied", hp0, hp1, h->base_atk, h->atk_flags);
    return 1;
}

/* ---------------------------------------------------------------- API */

int pvp_install(void)
{
    static const uint8_t nop6[6] = {0x66,0x0F,0x1F,0x44,0x00,0x00};
    uint8_t with[17], *thunk;
    int32_t rel;
    int i;
    s_ok = 0;
    for (i = 0; i < (int)(sizeof s_sig / sizeof s_sig[0]); i++) {
        if (memcmp(RF4(s_sig[i].rva), s_sig[i].b, sizeof s_sig[i].b)) {
            mp_log("pvp: %s at +%X has unexpected bytes; PvP disabled", s_sig[i].name, s_sig[i].rva);
            return 0;
        }
    }
    if (!(thunk = exec_alloc(16))) { mp_log("pvp: no thunk memory"); return 0; }
    thunk[0] = 0xFF; thunk[1] = 0x25; *(uint32_t *)(thunk + 2) = 0;    /* jmp [rip+0] */
    *(uint64_t *)(thunk + 6) = (uint64_t)(uintptr_t)pvp_pair_cb;
    with[0] = 0x48; with[1] = 0x8B; with[2] = 0xCB;                   /* mov rcx, rbx */
    with[3] = 0x48; with[4] = 0x8B; with[5] = 0xD7;                   /* mov rdx, rdi */
    with[6] = 0xE8;                                                   /* call thunk */
    rel = (int32_t)(thunk - ((uint8_t *)RF4(PVP_RVA_PairCallSite) + 11));
    memcpy(with + 7, &rel, 4);
    memcpy(with + 11, nop6, 6);
    if (!patch_bytes(PVP_RVA_PairCallSite, s_siteOld, with, 17, "pvp pair handler call")) return 0;
    s_ok = 1;
    s_okBusy = !memcmp(RF4(RVA_Npc_IsBusy_pvp), s_sigBusy, sizeof s_sigBusy);
    if (!s_okBusy) mp_log("pvp: Npc_IsBusyOrInaccessible at +%X has unexpected bytes; no glove grabs, thrown items do nothing", RVA_Npc_IsBusy_pvp);
    s_okPush =!memcmp(RF4(RVA_Actor_CollideAndPushPairApart), s_sigPush, sizeof s_sigPush);
    if (!s_okPush) mp_log("pvp: Actor_CollideAndPushPairApart at +%X has unexpected bytes; players are not solid", RVA_Actor_CollideAndPushPairApart);
    spells_install();
    s_okPairs = hook_call(RVA_IteratePairsCallSite, RVA_HitTask_IterateAllChannelPairs, (void *)pairs_hook);
    if (!s_okPairs) mp_log("pvp: pair pass not wrapped; spells cast with friendly fire on keep it, and only this player is pushed by puppets");
    {   /* thrown items meet the puppets (throw_hook) */
        int k, n = 0;
        for (k = 0; k < (int)(sizeof s_throwSites / sizeof s_throwSites[0]); k++)
            n += hook_call(s_throwSites[k], RVA_Item_ApplyThrowVelocity, (void *)throw_hook);
        mp_log("pvp: %d/%d throw sites hooked (thrown items hit players)", n, (int)(sizeof s_throwSites / sizeof s_throwSites[0]));
        for (n = 0, k = 0; k < (int)(sizeof s_numSites / sizeof s_numSites[0]); k++)
            n += hook_call(s_numSites[k], PVP_RVA_DamageNumber_Spawn, (void *)num_hook);
        if (n != (int)(sizeof s_numSites / sizeof s_numSites[0]))
            mp_log("pvp: damage numbers %d/%d hooked; some are not shown to the others", n, (int)(sizeof s_numSites / sizeof s_numSites[0]));
    }
    mp_log("pvp: installed (off until enabled)");
    return 1;
}

void pvp_set_enabled(int on)
{
    on = on ? 1 : 0;
    if (on != s_on) mp_log("pvp: friendly fire %s", on ? "ON" : "off");
    s_on = s_ok && on;
    if (!s_on) {   /* the spells and thrown items still carrying ch7 lose it in pairs_hook */
        uint8_t *me = local_actor(), *atk = me ? AT(uint8_t *, me, A_ATTACK_VOL) : NULL;
        if (atk) AT(uint8_t, atk, HV_TESTMASK) &= (uint8_t)~CH_PVP;
        if (!s_throw) s_inN = 0;   /* queued items still apply while throws are on (apply_one drops the hits) */
        grab_off();
    }
}

/* OPT_THROW_ITEMS: items thrown at another player reach it (food heals, medicine cures, a harmful item
 * hurts) whether friendly fire is on or off; the user asked for them apart (2026-10-21). */
void pvp_set_throw(int on)
{
    on = s_ok && on;
    if (on != s_throw) mp_log("pvp: thrown items at players %s", on ? "ON" : "off");
    s_throw = on;
}

int pvp_enabled(void) { return s_on; }

/* Arrival spread: players who join or enter a map together are put on the same spot by the game (the
 * same door, the same save position). When an arrival ends (GSF_ARRIVING 1 -> 0) with another player's
 * puppet within 4 units, this PC's player steps aside by player number: the host stays, player 2 goes
 * 8 units right, player 3 8 left, player 4 16 right. */
static void arrival_spread(uint8_t *me)
{
    static int wasArriving;
    int arriving = (gsf() & GSF_ARRIVING_) != 0, k, idx = mp_player_index();
    int32_t off;
    if (!(wasArriving && !arriving)) { wasArriving = arriving; return; }
    wasArriving = arriving;
    if (!s_solid || !me || idx <= 0) return;
    for (k = 1; k <= 3; k++) {
        uint8_t *p = (uint8_t *)puppet_actor(k);
        int32_t dx, dy;
        if (!p || task_dying(p)) continue;
        dx = AT(int32_t, me, A_X) - AT(int32_t, p, A_X);
        dy = AT(int32_t, me, A_Y) - AT(int32_t, p, A_Y);
        if (dx > -(4 << 12) && dx < (4 << 12) && dy > -(4 << 12) && dy < (4 << 12)) break;
    }
    if (k > 3) return;
    off = (int32_t)((idx + 1) / 2) * (8 << 12);
    AT(int32_t, me, A_X) += (idx & 1) ? off : -off;
    mp_log("pvp: arrived on another player's spot; stepped %s %d units", (idx & 1) ? "right" : "left", off >> 12);
}

void pvp_tick(void)
{
    uint8_t *me, *atk, *body;
    int i, n;
    s_nreg = 0;                      /* volumes from the last tick were tested by the last HitTask_Tick */
    if (!s_ok) return;
    me = local_actor();
    s_solid = s_okPush && options_get(OPT_SOLID_PLAYERS);
    __try { arrival_spread(me); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (field_ok()) {
        /* solid players: slot 0's body volume tests ch7 (only puppet volumes are ever in it) */
        body = AT(uint8_t *, me, A_BODY_VOL);
        if (body) {
            if (s_solid) AT(uint8_t, body, HV_TESTMASK) |= CH_PVP;
            else AT(uint8_t, body, HV_TESTMASK) &= (uint8_t)~CH_PVP;
        }
    }
    if (!s_on && (s_holdSlot || s_holdPose)) grab_off();   /* friendly fire went off without pvp_set_enabled(0) */
    if (!s_on && !s_solid && !s_throw) return;
    if (field_ok()) {
        /* slot 0's weapon (and every spell cast from now on, which copies these masks) tests ch7 */
        atk = AT(uint8_t *, me, A_ATTACK_VOL);
        if (atk && s_on) AT(uint8_t, atk, HV_TESTMASK) |= CH_PVP;
        /* no puppet volume while the task pool is paused (talk, quick menu): HitTask_Tick may not run then,
         * so the pool is not emptied and an entry would outlive a body despawned meanwhile (its next
         * HitTask_Tick writes +140 of every entry; pvp_actor_gone also takes it out on a destroy) */
        if (!actor_paused(me))
            for (i = 1; i <= 3; i++) {
                uint8_t *p = (uint8_t *)puppet_actor(i);
                if (p) register_puppet_volume(p);
            }
    }
    if (!s_on && !s_throw) return;
    if (s_on) grab_tick(me);
    /* incoming hits, oldest first; an entry that cannot be applied yet waits up to IN_TIMEOUT ticks */
    n = s_inN;
    for (i = 0; i < n; i++) {
        InHit e = s_in[s_inHead];
        s_inHead = (s_inHead + 1) % IN_Q;
        s_inN--;
        if (apply_one(&e)) continue;
        if (mp_tick() - e.t > IN_TIMEOUT) { push_result(e.attacker, PVPR_DROPPED, 0, e.h.serial); continue; }
        s_in[(s_inHead + s_inN) % IN_Q] = e;   /* back of the queue */
        s_inN++;
    }
}

/* puppet.c, a body's destroy: nothing here may keep pointing at it. Its ch7 volume leaves the hit pool (an
 * entry from a frame whose HitTask_Tick did not run would be written by the next one: +140 of every entry),
 * and this player lets go of it when it carried this player (a glove grab: +272 is read by
 * Actor_TickWhileCarriedByMount every tick). */
void pvp_actor_gone(void *actor)
{
    uint8_t *a = (uint8_t *)actor, *me, *vol, *hs, **pool;
    int i, j, n;
    if (!s_ok || !a) return;
    __try {
        me = local_actor();
        if (me && AT(uint8_t *, me, A_CARRIED_BY) == a) {
            AT(uint8_t *, me, A_CARRIED_BY) = NULL;   /* the carried tick lets go */
            mp_log("pvp: the body carrying me is destroyed; released");
        }
        if (s_heldActor == a) { s_heldBy = 0; s_heldActor = NULL; }
        vol = AT(uint8_t *, a, A_BODY_VOL);
        hs = RF4V(uint8_t *, PVP_RVA_g_hitTaskScratchState);
        for (i = j = 0; i < s_nreg; i++) if (s_reg[i] != vol) s_reg[j++] = s_reg[i];
        s_nreg = j;
        if (vol && hs && (pool = AT(uint8_t **, hs, 0)) != NULL) {
            n = AT(uint16_t, hs, 0x30);
            if (n > 256) n = 256;
            for (i = j = 0; i < n; i++) if (pool[i] != vol) pool[j++] = pool[i];
            if (j != n) {   /* registered in ch7 only (register_puppet_volume): one per entry in channel 7's count */
                uint8_t c7 = AT(uint8_t, hs, 16 + 7);
                AT(uint8_t, hs, 16 + 7) = (uint8_t)(c7 > n - j ? c7 - (n - j) : 0);
                for (i = j; i < n; i++) pool[i] = NULL;
                AT(uint16_t, hs, 0x30) = (uint16_t)j;
                mp_log("pvp: %d pool entr%s of a destroyed body removed", n - j, n - j == 1 ? "y" : "ies");
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int pvp_take_outgoing(PvpHit *out)
{
    if (!s_outN) return 0;
    *out = s_out[s_outHead];
    s_outHead = (s_outHead + 1) % OUT_Q;
    s_outN--;
    return 1;
}

void pvp_apply_incoming(const PvpHit *h, int attacker_player)
{
    InHit *e;
    if (!h) return;
    if (!((h->flags & PVPF_ITEM) ? s_throw : s_on)) { push_result(attacker_player, PVPR_DROPPED, 0, h->serial); return; }
    if (s_inN == IN_Q) { s_inHead = (s_inHead + 1) % IN_Q; s_inN--; }
    e = &s_in[(s_inHead + s_inN) % IN_Q];
    e->h = *h;
    e->attacker = attacker_player;
    e->t = mp_tick();
    s_inN++;
}

int pvp_take_result(PvpResult *out)
{
    if (!s_resN) return 0;
    *out = s_res[s_resHead];
    s_resHead = (s_resHead + 1) % RES_Q;
    s_resN--;
    return 1;
}

void pvp_show_result(int victim_slot, const PvpResult *r)
{
    static DWORD lastLog;
    uint8_t *p;
    int shown = 0;
    if (!s_ok || !r) return;
    grab_result(victim_slot, r);
    if ((r->flags & PVPR_APPLIED) && r->damage > 0) {
        p = (uint8_t *)puppet_actor(victim_slot);
        if (p && field_ok()) {
            /* kind 0 = the colour a monster's damage number uses (Combat_ApplyDamageAndEffects: kind 1 is
             * a player-side defender, +4 crit); (24, 0) as that caller passes. y as Combat_ResolveHit
             * places it: the actor's y minus its height (u16 +0xAC << 11), above the head */
            int32_t y = AT(int32_t, p, A_Y) - ((int32_t)AT(uint16_t, p, 0xAC) << 11);
            ((DmgNumFn)RF4(PVP_RVA_DamageNumber_Spawn))(p, r->damage > 99999999 ? 99999999 : r->damage, AT(int32_t, p, A_X), y, 0, 24, 0);
            shown = 1;
        }
    }
    if (GetTickCount() - lastLog > 2000) {   /* diagnostics: what the attacker got back */
        lastLog = GetTickCount();
        mp_log("pvp: result from slot %d: flags %X damage %d serial %X -> %s", victim_slot, r->flags, r->damage, r->serial,
               shown ? "number shown" : !(r->flags & PVPR_APPLIED) ? "not applied there" : r->damage <= 0 ? "no damage"
               : !puppet_actor(victim_slot) ? "no puppet here" : "field not ready");
    }
}

/* ------------------------------------------------------------------ local test: the echo hits back */

/* mode=local: the echo puppet replays this player's moves `delay` ticks late, dx to the right. When
 * this player's attack window arms (attack volume active with a new serial), its AttackInfo is
 * recorded; `delay` ticks later, when the echo plays that swing, it is delivered to this player
 * through pvp_apply_incoming as a hit from the echo (puppet 1) if this player stands within reach of
 * where the echo is. Damage, knockback and i-frames are then the game's, exactly as for a real guest. */
#define ECHO_RING 64
static struct { uint32_t t; PvpHit h; } s_echoRec[ECHO_RING];
static int s_echoN;

void pvp_local_echo_attacks(int on, int delay, int32_t dx_q12)
{
    static uint32_t lastSerial;
    uint8_t *me = local_actor(), *a;
    uint32_t now = mp_tick();
    int i;
    if (!on || !s_ok || !s_on || !me) { s_echoN = 0; return; }
    a = AT(uint8_t *, me, A_ATTACK_VOL);
    if (a && GetEnvironmentVariableA("RF4MP_TRACE_ATK", NULL, 0)) {   /* test: log the attack volume as it changes */
        static uint32_t pf, ps; static int32_t pb;
        uint32_t f = AT(uint32_t, a, HV_FLAGS), sr = AT(uint32_t, a, HV_SERIAL); int32_t bb = AT(int32_t, a, AI_BASE);
        if (f != pf || sr != ps || bb != pb) mp_log("atk vol: flags %08X serial %u base %d test %02X", f, sr, bb, AT(uint8_t, a, HV_TESTMASK));
        pf = f; ps = sr; pb = bb;
    }
    if (a && !(AT(uint32_t, a, HV_FLAGS) & 2) && AT(int32_t, a, AI_BASE) > 0 && AT(uint32_t, a, HV_SERIAL) != lastSerial
        && s_echoN < ECHO_RING) {
        PvpHit *h = &s_echoRec[s_echoN].h;
        lastSerial = AT(uint32_t, a, HV_SERIAL);
        memset(h, 0, sizeof *h);
        h->victim = 1;
        h->version = PVP_VER;
        h->room = RF4V(uint16_t, PVP_RVA_g_currentRoomId);
        h->att_x = AT(int32_t, me, A_X) + dx_q12;
        h->att_y = AT(int32_t, me, A_Y);
        h->atk_flags = AT(uint32_t, a, AI_FLAGS);
        h->base_atk = AT(int32_t, a, AI_BASE);
        h->mult_q12 = AT(int32_t, a, AI_MULT);
        h->kb_x = AT(int32_t, a, AI_KB_X);
        h->kb_speed = AT(int32_t, a, AI_KB_SPEED);
        h->launch = AT(int32_t, a, AI_LAUNCH);
        h->launch_add = AT(int32_t, a, AI_LAUNCH_ADD);
        h->kb_strength = AT(int16_t, a, AI_KB_STRENGTH);
        for (i = 0; i < 7; i++) h->proc[i] = AT(uint16_t, a, AI_PROC + 2 * i);
        h->serial = lastSerial;
        s_echoRec[s_echoN].t = now;
        s_echoN++;
    }
    while (s_echoN && now - s_echoRec[0].t >= (uint32_t)delay) {
        PvpHit h = s_echoRec[0].h;
        int32_t ddx = AT(int32_t, me, A_X) - h.att_x, ddy = AT(int32_t, me, A_Y) - h.att_y;
        memmove(&s_echoRec[0], &s_echoRec[1], (size_t)(--s_echoN) * sizeof s_echoRec[0]);
        if (ddx < 0) ddx = -ddx;
        if (ddy < 0) ddy = -ddy;
        if (ddx <= (40 << 12) && ddy <= (24 << 12)) {   /* about a sword's reach around the echo */
            mp_log("pvp: echo swing reaches you (serial %u)", h.serial);
            pvp_apply_incoming(&h, 1);
        }
    }
}

