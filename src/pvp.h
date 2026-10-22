/* pvp.c: optional friendly fire between players (host toggle, default off). See DESIGN.md section 8.
 *
 * Attacker PC: the puppet's own body volume is registered in hit channel 7 (unused by the game),
 * and only the LOCAL player's attack volume (and the spells it casts, which copy its masks) test
 * channel 7. A patched indirect call in Hit_InvokePairHandlersAndRecordRecentHitId sends
 * "local attack vs puppet" pairs to pvp.c instead of Combat_ResolveHit, which records the hit
 * (PvpHit = the attack's AttackInfo fields) and plays a hit spark + sound. The puppet takes nothing.
 *
 * Victim PC: pvp_apply_incoming builds an AttackInfo from the PvpHit, owned by the attacker's
 * puppet on this PC, and runs the game's own Combat_ResolveHit against slot 0's body volume:
 * defence, element, crit, status procs, flinch, knockback, i-frames and KO are all the game's. */
#pragma once
#include <stdint.h>

#define PVP_VER 2   /* v2: + item[28], item_status (thrown items) */

/* PvpHit.flags */
#define PVPF_PROJECTILE  0x0001   /* the attack volume belonged to a spell/projectile actor (owner flag 0x100) */
#define PVPF_OWNER_BOOST 0x0002   /* attacker misc_combat_flags 0x10000 (Combat_ComputeDamage step 12) */
#define PVPF_ITEM        0x0010   /* a thrown item touched the victim: item[] / item_status are its record and
                                     status word; the victim's PC uses it on its player (Item_UseOnActor) */
#define PVPF_GRAB        0x0004   /* gloves: grab the stunned victim (no damage); the victim's PC attaches
                                     its player to the attacker's puppet (Actor_OnGrabbedByMount) */
#define PVPF_THROW       0x0008   /* gloves: throw the held victim (Actor_TickWhileCarriedByMount throws) */

#pragma pack(push, 1)
typedef struct {
    uint8_t  victim;        /* player (peer) index of the puppet that was hit: puppet_player_of() */
    uint8_t  version;       /* PVP_VER */
    uint16_t room;          /* attacker's g_currentRoomId; the victim drops hits from another room */
    uint16_t flags;         /* PVPF_* */
    uint16_t crit_q12;      /* attacker stats+72 crit chance (0 for projectiles, like Combat_ResolveHit) */
    int32_t  att_x, att_y;  /* attacker world position, Q12 (sanity check only) */
    int16_t  anchor_x;      /* attack volume +176 / +178 (whole units): hit-spark midpoint */
    int16_t  anchor_y;
    uint32_t atk_flags;     /* AttackInfo +320: element bits, 0x80 magic, 0x200 ignore-def, ... */
    int32_t  base_atk;      /* AttackInfo +324: raw attack (attacker ATK/MAT, weapon, buffs), plain units */
    int32_t  mult_q12;      /* AttackInfo +328: motion value / charge multiplier (0 = 1.0) */
    int32_t  kb_x;          /* AttackInfo +304 */
    int32_t  kb_speed;      /* AttackInfo +308: knockback speed, Q12 units/frame */
    int32_t  launch;        /* AttackInfo +312 */
    int32_t  launch_add;    /* AttackInfo +316 */
    int16_t  kb_strength;   /* AttackInfo +332: stagger strength */
    uint16_t hunger;        /* AttackInfo +334 */
    uint16_t proc[7];       /* AttackInfo +340..+352: poison, seal, paralysis, sleep, fatigue, cold, faint */
    uint16_t hp_drain;      /* AttackInfo +354 */
    uint32_t acc_bits;      /* attacker accessory special bits (Player_CheckStatusFlag), e.g. 0x4000000 pierce */
    uint32_t serial;        /* attack volume serial (+4): one per armed hit window */
    uint8_t  reserved[4];
    uint8_t  item[28];      /* PVPF_ITEM: the thrown item actor's record (+380) */
    uint16_t item_status;   /* PVPF_ITEM: its status word (+180) */
    uint16_t item_pad;
} PvpHit;

/* victim -> attacker: what the hit did (optional, for the attacker's damage number) */
typedef struct {
    uint8_t  attacker;      /* player index of the attacker (routing: send it there) */
    uint8_t  flags;         /* PVPR_* */
    uint16_t reserved;
    int32_t  damage;        /* HP lost by the victim (0 = blocked / invulnerable / miss) */
    uint32_t serial;        /* PvpHit.serial */
} PvpResult;
#pragma pack(pop)

#define PVPR_APPLIED 0x01   /* Combat_ResolveHit ran */
#define PVPR_KO      0x02   /* the victim's HP is 0 after the hit */
#define PVPR_GRABBED 0x08   /* a PVPF_GRAB took: the victim is held */
#define PVPR_DROPPED 0x04   /* not applied (PvP off here, other room, no attacker puppet, timed out) */

typedef char pvp_hit_size_check[(sizeof(PvpHit) == 112) ? 1 : -1];

/* monsters.c: hits between players and shared monsters (0 not mine, 1 counted, 2 rejected) */
typedef int (__fastcall *PvpMonsterHitCb)(void *atk_vol, void *target_vol);
/* every damage number the game spawns (all DamageNumber_Spawn call sites), before it is spawned:
 * monsters.c forwards the ones over shared monsters */
typedef void (__fastcall *PvpNumberCb)(void *actor, int value, int x, int y, char kind, char a6, uint8_t a7);
void pvp_set_number_cb(PvpNumberCb cb);
void pvp_set_monster_hit_cb(PvpMonsterHitCb cb);

int  pvp_install(void);                     /* verify bytes, patch the pair-handler call; once. 0 = PvP unavailable */
void pvp_set_enabled(int on);               /* runtime toggle (host decides, mp.c distributes); default off */
void pvp_set_throw(int on);                 /* thrown items reach other players (OPT_THROW_ITEMS), apart from friendly fire */
int  pvp_enabled(void);
void pvp_tick(void);                        /* once per tick, AFTER puppet_tick (mp.c tick hook, before Task_RunTickChain) */
void pvp_actor_gone(void *actor);           /* puppet.c: a body is destroyed (hit pool entry, a carry of this player) */
int  pvp_take_outgoing(PvpHit *out);       /* hits this PC's player landed on puppets; 1 = got one */
void pvp_apply_incoming(const PvpHit *h, int attacker_player);   /* queue a hit on my slot 0 (applied in pvp_tick) */
int  pvp_take_result(PvpResult *out);       /* results of applied/dropped incoming hits; send to out->attacker */
/* the numbers a thrown item (food, medicine, ...) made over my player, for every other player */
#define PVP_NUM_MAX 8
#pragma pack(push, 1)
typedef struct { int32_t value, dx, dy; uint8_t kind, a6, a7, pad; } PvpNumber;   /* DamageNumber_Spawn args, x/y from the actor */
typedef struct { uint8_t count, pad[3]; PvpNumber n[PVP_NUM_MAX]; } PvpNumbers;
#pragma pack(pop)
int  pvp_take_numbers(PvpNumbers *out);
/* partyheal (companions.c): record the numbers spawned over `actor` (this PC's player) from here to
 * pvp_numbers_end, which queues them for everyone (pvp_take_numbers); 1 = some were spawned */
void pvp_numbers_begin(void *actor);
int  pvp_numbers_end(void);
void pvp_show_numbers(int slot, const PvpNumbers *n);   /* over the puppet in slot */
void pvp_show_result(int victim_player, const PvpResult *r);    /* attacker side: damage number over the puppet */
/* mode=local test: the echo's swings (this player's own, `delay` ticks late, dx right) hit this player */
void pvp_local_echo_attacks(int on, int delay, int32_t dx_q12);
