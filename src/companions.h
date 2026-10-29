/* companions.c: the other players' companions and mounts on this PC. See DESIGN.md.
 *
 * Each PC streams up to 3 actors that walk with its player: g_playerActor[1] and [2] (villager or
 * tamed-monster companions) and, while riding, the mount (player +0x108) when it is not one of those.
 * The receiver shows each one as a "companion puppet": an actor made by the game's own
 * Actor_SpawnAtPos (villagers: Npc_BuildCharNpcActorTask, monsters: Actor_SpawnByCharId) that is in no
 * party array, no NPC record and no kill list, whose state tick is empty (no AI, no schedule), whose
 * post-tick only syncs the scene node (no physics, no hit volumes = no push, no damage, no talk) and
 * whose position, facing, model and clip come from the stream. A companion puppet exists only while
 * the sender's player puppet exists here (same map, in the field) and dies with it.
 *
 * v1 rules: a remote VILLAGER companion is not shown while that villager has its own actor on this
 * PC (NPC record +0x40 set: standing on this map, or this player's own companion); it is despawned
 * (not hidden) while a scene runs here. Char ids shown: 1..47 (villagers), 48..199 and 359..391
 * (monsters), v4: bosses 200..253 (the boss BGM and the kill-aggregate slot of their spawn undone); the
 * event/special ranges 254..358 are skipped (their spawn paths register event actors or join the party).
 *
 * Barn monsters (CompState.farm_slot_p1, the g_MonsterFarmTable record) are one animal in a shared
 * barn. While another player has record r out (party slot or mount), a barn actor of r on this PC
 * (g_farmMonsterMng +256 slots) is "away": it is suspended (state tick empty, post-tick only hides
 * the node: no AI, no movement, no hit volumes = no talk, push or damage; destroy wrapped) and comes
 * back unchanged when the other player puts r away. A remote companion whose record is in THIS
 * player's own party is not shown (both took it out in the same window). Nothing is written to the
 * monster table or the save by the receiver. The host can return a leaving player's monsters to the
 * barn (companions_return_monsters).
 *
 * v3: the sender's status conditions (+0xB4) are drawn as the game's status icon over the puppet, its HP
 * goes to the HUD (companions_hp), and the sounds its actor plays (attack-timeline op 45, the villager
 * voice functions) are replayed at the puppet.
 * v4: the attack effects of a party-slot companion (attack-timeline op 43, Effect_ApplyByKindAndSpawn) are
 * replayed on its puppet, visual only: companions_pair_filter (called first in pvp.c's pair handler) keeps
 * every hit volume owned in a companion puppet's task subtree from hitting or healing anything here,
 * and the kinds that act without hit volumes (broadcasts, summons, ...) are never replayed.
 * v5: the message also carries this PC's PLAYER's own effects (PlayerFxBlock after the entries): op 43
 * effect casts (spells, staff shots, rune abilities) and op 42 actions (weapon-skill / charge / ex-move
 * visuals) of g_playerActor[0]'s attack timeline. v6 adds caster-side spell actor transforms and lifetimes;
 * receivers draw those samples on the replayed effects instead of choosing targets locally. */
#pragma once
#include <stdint.h>

#define COMP_VER        6       /* v5: PlayerFxBlock; v6: caster-side visual samples for player effects */
#define COMP_MAX        3       /* party slots 1, 2 + a mount outside the party */
#define COMP_SEND_EVERY 2       /* sender ticks between messages (30 Hz) */

/* CompState.slot */
#define CSLOT_PARTY1    0       /* g_playerActor[1] */
#define CSLOT_PARTY2    1       /* g_playerActor[2] */
#define CSLOT_MOUNT     2       /* the ridden monster when it is in neither party slot */

/* CompState.flags */
#define CSF_HIDDEN      0x01    /* sender's actor node hidden (scene node flag bit 0) */
#define CSF_LOOP        0x02    /* model flags 0x4: clip loops */
#define CSF_MOUNT       0x04    /* the sender rides this actor (rider +0x10 bit 0x4000, rider +0x108 == it) */
#define CSF_VILLAGER    0x08    /* char id < 48 */
#define CSF_KO          0x10    /* stats +0 (HP) <= 0: knocked out (the pose itself is the streamed clip) */
#define CSF_DIZZY       0x20    /* stunfx: the actor's task tick is the dizzy tick (+0xA9F60): the yellow chicks over the
                                   puppet (puppet_dizzy_show). Always 0 before 2026-10-23 (same COMP_VER: ignored by older builds) */

/* CompState.emote: the actor's speech-bubble icon (+320, written by Actor_ShowEmote +0xA52E0) */
#define CEMO_ICON(e)    ((e) & 0x1F)    /* 0 = none / cleared, 1..28 */
#define CEMO_SEQ(e)     ((e) >> 5)      /* +1 (mod 8) each time the sender sees a new nonzero icon */

/* CompState.sfx: the newest COMP_SFX sounds the sender's actor played (v3), sfx[i] has number sfx_seq - i */
#define COMP_SFX        3
/* CompState.fx: the newest COMP_FX effects the sender's actor cast through op 43 (v4), fx[i] has number fx_seq - i */
#define COMP_FX         3

#pragma pack(push, 1)
/* one op 43 effect cast (Effect_ApplyByKindAndSpawn as it reached the kind dispatch) */
typedef struct {
    uint16_t kind;          /* g_currentEffectKind (+0xE956AC) after the call; COMP_FX_NONE = empty */
    int16_t  level;         /* g_currentEffectLevel (+0xE956A8) */
    uint16_t face9c, face9e;/* caster +0x9C / +0x9E at the call (projectiles fly along +0x9E) */
    uint64_t rng;           /* g_mmixRandomState (+0xE980A8) at the call (spreads) */
} CompFx;                   /* 16 bytes */
#define COMP_FX_NONE    0xFFFFu
typedef struct {
    uint8_t  slot;          /* CSLOT_* */
    uint8_t  gen;           /* sender: +1 whenever the actor in this slot changes (receiver respawns) */
    uint16_t char_id;       /* actor +0x08 */
    int32_t  x, y;          /* actor +0x58 / +0x5C, Q12 */
    int32_t  z;             /* actor +0x50 height_off_z, Q12 */
    int32_t  depth;         /* actor +0x60 pos_z, Q12 */
    uint16_t facing;        /* actor +0x9C */
    uint16_t model_yaw;     /* actor +0xA2 */
    uint16_t anim;          /* actor +0x1D0 current clip archive (absolute file index) */
    uint16_t action_state;  /* actor +0x1CC */
    float    anim_time;     /* model +392 */
    int16_t  rate_q8;       /* model +384, Q8 */
    uint16_t scale;         /* actor +0x88 scale_x, Q12 */
    uint16_t model_res;     /* actor +0x1D8 attached model file index (outfit / swimsuit / tame variant) */
    uint16_t model_base;    /* actor +0x220 */
    uint16_t anim_base;     /* actor +0x222 */
    uint16_t outfit;        /* actor +0x1E8 */
    uint16_t weapon;        /* stats +180 (villagers only; monsters build their own at spawn) */
    uint16_t shield;        /* stats +182, bit 15 = suppressed */
    uint16_t accessory;     /* stats +184 */
    uint8_t  flags;         /* CSF_* */
    uint8_t  equip_hide;    /* PEQ_* (puppet.h) of the actor's three held models */
    int8_t   tile_x, tile_y;/* actor +0xCC / +0xD0 */
    uint8_t  farm_slot_p1;  /* barn monsters: g_MonsterFarmTable record (actor +486) + 1; 0 = none (villager, wild) */
    uint8_t  emote;         /* CEMO_ICON | CEMO_SEQ << 5 */
    uint8_t  ailments;      /* v3: actor +0xB4 & 0x7F (0x01 poison, 0x02 seal, 0x04 paralysis, 0x08 sleep, 0x10 fatigue,
                               0x20 cold, 0x40 faint): the status-condition icon */
    uint8_t  hp_q8;         /* v3: stats +0 / stats +8 scaled to 1..255 (0 = HP <= 0 or no stats): the HUD bar */
    uint8_t  sfx_seq;       /* v3: number of the newest sound (+1 per sound, mod 256) */
    uint8_t  reserved;
    uint32_t sfx[COMP_SFX]; /* v3: sound ids (Sfx_PlayAtWorldPos), newest first; 0 = none */
    uint8_t  fx_seq;        /* v4: number of the newest effect cast (+1 per cast, mod 256) */
    uint8_t  fx_reserved[3];
    CompFx   fx[COMP_FX];   /* v4: newest first; kind COMP_FX_NONE = none */
} CompState;                /* 124 bytes */

/* v5: one effect of this PC's player (g_playerActor[0]) as its attack timeline started it */
#define PFX_OP_ACTION   42      /* AnimEvent_Op42_TriggerActionAtActorPos (+0xAC8B0): Action_TriggerAttacker(task, id, {x, y, depth}) */
#define PFX_OP_EFFECT   43      /* AnimEvent_Op43_TriggerEffectKind (+0xAC940): the kind as it reached g_effectKindSpawnTable */
#define PFX_MAX         4       /* casts per message (a message every COMP_SEND_EVERY frames) */
typedef struct {
    uint8_t  op;            /* PFX_OP_*; 0 = empty */
    uint8_t  cast_seq;      /* unique number for matching this cast's streamed visual tasks */
    uint16_t id;            /* effect kind (g_currentEffectKind +0xE956AC after the call) / action id (op operand) */
    int16_t  level;         /* g_currentEffectLevel (+0xE956A8): the charge level; 0 for an action */
    uint16_t pseq;          /* PuppetState.seq of this PC's last capture before the cast: when the puppet plays it */
    uint16_t face9c, face9e;/* caster +0x9C / +0x9E at the call (spawns aim along +0x9E) */
    int32_t  x, y, depth;   /* caster +0x58 / +0x5C / +0x60 at the call (Q12): where it leaves */
    uint64_t rng;           /* g_mmixRandomState (+0xE980A8) at the call (spreads, debris) */
} PlayerFx;                 /* 32 bytes */
typedef struct {
    uint8_t  seq;           /* number of the newest cast (+1 per cast, mod 256) */
    uint8_t  reserved[3];
    PlayerFx fx[PFX_MAX];   /* newest first (fx[i] has number seq - i) */
} PlayerFxBlock;            /* 132 bytes */

/* v6: snapshots of the caster's live spell actors, so receivers render the same trajectory/lifetime. */
#define PFX_VISUAL_MAX 32
typedef struct {
    uint8_t  cast_seq;      /* PlayerFx.cast_seq */
    uint8_t  root;          /* direct effect-task child ordinal created by the cast */
    uint8_t  node_flags;    /* bits 1..7: actor ordinal; bit 0: actor visible */
    int32_t  x, y, z, depth;/* actor transform in Q12 */
    uint16_t facing;
} PlayerFxVisual;           /* 21 bytes */
typedef struct {
    uint16_t tick;          /* sender's stream tick */
    uint8_t  count;
    PlayerFxVisual v[PFX_VISUAL_MAX];
} PlayerFxVisualBlock;      /* 675 bytes */

typedef struct {
    uint8_t  type;          /* proto message type (M_COMPANIONS) */
    uint8_t  from;          /* sender's player index (the host rewrites it when relaying) */
    uint16_t seq;           /* sender's tick counter (advances COMP_SEND_EVERY per message) */
    uint16_t map;           /* sender's g_currentRoomId */
    uint8_t  count;         /* entries that follow (0..COMP_MAX) */
    uint8_t  version;       /* COMP_VER */
    CompState e[COMP_MAX];
    uint8_t  room[sizeof(PlayerFxBlock) + sizeof(PlayerFxVisualBlock)]; /* player effects follow the entries */
} MsgCompanions;            /* 8 + 3 * 124 + 132 + 675 = 1187 bytes max */
#pragma pack(pop)

typedef char comp_fx_size_check[(sizeof(CompFx) == 16) ? 1 : -1];
typedef char comp_state_size_check[(sizeof(CompState) == 124) ? 1 : -1];
typedef char comp_pfx_size_check[(sizeof(PlayerFx) == 32 && sizeof(PlayerFxBlock) == 132 && sizeof(PlayerFxVisual) == 21 && sizeof(PlayerFxVisualBlock) == 675) ? 1 : -1];
typedef char comp_msg_size_check[(sizeof(MsgCompanions) == 1187) ? 1 : -1];
#define COMP_MSG_HDR 8
#define COMP_MSG_LEN(count) (COMP_MSG_HDR + (count) * (int)sizeof(CompState) + (int)sizeof(PlayerFxBlock) + (int)sizeof(PlayerFxVisualBlock))

/* Healing other players (partyheal, DESIGN.md section 7 "Healing other players"): the caster's PC sends one
 * PartyHeal to each other player its Cure / Cure All / Medi* reached (M_PVP_HEAL, reliable, caster -> host ->
 * target); the target's PC applies it to its own player and party companions. */
#define PHEAL_VER     1
#define PHT_PLAYER    0x01    /* PartyHeal.targets: the target's player (g_playerActor[0]) */
#define PHT_PARTY1    0x02    /* its g_playerActor[1] (CSLOT_PARTY1), char id in comp_char[0] */
#define PHT_PARTY2    0x04    /* its g_playerActor[2] (CSLOT_PARTY2), char id in comp_char[1] */
#pragma pack(push, 1)
typedef struct {
    uint8_t  version;       /* PHEAL_VER */
    uint8_t  targets;       /* PHT_* */
    uint16_t kind;          /* effect kind: 46 Cure, 47 Cure All, 50..52 Medi Poison / Paralysis / Seal */
    int16_t  level;         /* g_currentEffectLevel (+0xE956A8) of the cast (the Medi spells cure more from 4 and 9) */
    uint16_t room;          /* caster's g_currentRoomId: applied only on the same room */
    uint16_t serial;        /* caster's heal counter (+1 per cast that reaches another player) */
    uint16_t comp_char[2];  /* char ids (actor +0x08) of the reached party companions as the caster saw them */
    int32_t  amount;        /* Actor_DecrementHP argument for each target (negative = heal; 0 = no HP change) */
    int32_t  pct_q12;       /* nonzero: a share of each target's hp_max instead (spellfx.h sfx_heal_share) */
    uint8_t  reserved[2];
} PartyHeal;                /* 24 bytes */
typedef struct { uint8_t type, from, to; PartyHeal h; } MsgPartyHeal;   /* M_PVP_HEAL (proto.h) */
#pragma pack(pop)
typedef char comp_heal_size_check[(sizeof(PartyHeal) == 24 && sizeof(MsgPartyHeal) == 27) ? 1 : -1];
/* Caster: the next heal for another player; out->to = its puppet slot (1..3), type / from left to mp.c. 1 = got one. */
int  companions_take_heal(MsgPartyHeal *out);
/* Target: a heal from puppet slot `from` (queued; applied in companions_tick when still on that room, alive, new). */
void companions_apply_heal(int from, const PartyHeal *h);
void companions_heal_visual(int from, int to, const PartyHeal *h);   /* a third player's PC: the bursts only */

/* Once, after puppet_install(). Verifies code bytes; 0 = companion puppets disabled. */
int  companions_install(void);
/* Sender: fill *m for this PC (type/from left to mp.c). Returns the byte length to send (header +
 * count entries), 0 = nothing to send (not in a world). Call every COMP_SEND_EVERY frames. */
int  companions_capture(MsgCompanions *m);
/* Receiver: a message from puppet slot `peer` (1..3, same numbering as puppet_update). */
void companions_on_message(int peer, const MsgCompanions *m, int len);
/* Every frame on the game thread, AFTER puppet_tick() (also in mode=local). */
void companions_tick(void);
/* Player and companion spell effects after monsters_tick() registers mirror bodies, before Task_RunTickChain(). */
void companions_effects_tick(void);
/* The live companion puppet in CSLOT_* `slot` (0..COMP_MAX-1) of player-puppet `peer` (1..PUPPET_MAX_PEERS),
 * or NULL (none, despawned / dying, task killed, companion puppets off). NULL from the despawn on; a
 * pointer is good for the rest of the frame (companions_tick runs before monsters_tick). */
void *companions_actor(int peer, int slot);
/* hud.cpp (v3): the HP of the companion puppet in CSLOT_* `slot` of player-puppet `peer` as a fraction 0..1,
 * from the sender's stats; returns the puppet (NULL = no bar: none, hidden, the sender rides it, no HP). */
void *companions_hp(int peer, int slot, float *frac);
/* pvp.c's pair handler (Hit_InvokePairHandlersAndRecordRecentHitId's +0x98 call, a = attacker volume, b =
 * target volume), before anything else (v4): 1 = the pair belongs to a companion puppet's replayed effect and
 * must not count (return "handled, not a hit"): a's owner (HV_OWNER +0x90) is a companion puppet or in its
 * task subtree, or b's owner is in that subtree below the puppet (monsters.c's ch0 hurt volume of a companion
 * puppet is owned by the puppet itself and still takes the authority's monster hits). 0 = not ours.
 * v5, a player puppet's replayed effects (below the body: a body's own volumes are not touched): 1 the same,
 * 2 = an effect volume meeting a field monster: count it WITHOUT calling the handler (return 0 to the game:
 * the projectile bursts or stops as on the caster's PC, nothing happens to the monster here). */
int  companions_pair_filter(void *a, void *b);
/* Wherever puppet_world_unloading() is called: forget everything, touch nothing. */
void companions_world_unloading(void);
/* Wherever puppet_forget_peer() is called. */
void companions_forget_peer(int peer);
/* Host only: player `peer` (puppet slot 1..3) disconnected or went back to the title (call it next to
 * locks_player_left, BEFORE companions_forget_peer). The barn monsters it last had out go home in the
 * shared monster table the way MonsterFarm_RecallCompanionAndRehome does it (flags &= ~0x970, home
 * room, and "spawned here" 0x80 cleared when no actor of it exists on the host), so they do not stay
 * "in a party" in the host's world and save. Records another player or the host has out are left alone.
 * Needs the player's companion stream (show_players on). */
void companions_return_monsters(int peer);
/* mode=local: capture own companions, delay `delay` ticks (0..60) and feed them to peer 1 shifted
 * by dx_q12 (use the same delay/dx as puppet_local_echo so a mount lines up with the echo rider).
 * Call once per frame before companions_tick(). on = 0 removes the echo. */
void companions_local_echo(int on, int delay, int32_t dx_q12);
