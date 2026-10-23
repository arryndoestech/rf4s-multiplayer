/* puppet.c: the other players' bodies on this PC.
 * A puppet is a player actor (Player_CreatePlayerActorTask) that is NOT in g_playerActor[], has
 * its task hooks replaced (no input, no physics, no hit volumes, no triggers) and is driven only
 * by received PuppetState. See DESIGN.md section 7. */
#pragma once
#include <stdint.h>

#define PUPPET_MAX_PEERS   3        /* peer index 1..3 (0 = this PC, never a puppet) */
#define PUPPET_STATE_VER   5        /* 2: carried item, held models, riding; 3: mount_char (companions.c seats the rider);
                                       4: carried = the whole record word (id + quantity); 5: carrier */

/* PuppetState.flags */
#define PST_IN_FIELD   0x01   /* sender is in the field on `map` (not loading, no fade): show a body */
#define PST_HIDDEN     0x02   /* sender's own body is hidden (scene node flag bit 0) */
#define PST_LEST       0x04   /* control_flags 0x8000000 (clear = Frey) */
#define PST_ANIM_LOOP  0x08   /* model flags bit 0x4: current clip loops */
#define PST_BUSY       0x10   /* sender runs a scene/event (g_currentScene != NULL) */
#define PST_STUNNED    0x40   /* Npc_IsBusyOrInaccessible(sender): stunned / knocked about, glove-grabbable (pvp.c) */
#define PST_RIDING     0x20   /* actor +0x10 bit 0x4000: sender rides a monster (seated on its companion puppet, else hidden) */
#define PST_DIZZY      0x80   /* stunfx: the sender's task tick is the dizzy tick (+0xA9F60): the puppet gets the yellow
                                 chicks (puppet_dizzy_show). Was always 0 before 2026-10-23 (same version 5: older
                                 receivers ignore it, older senders never set it) */

/* PuppetState.equip_hide: the sender's held-item model is hidden this tick (MCModel +8 bit 0), so the
 * puppet's matching model is forced hidden too (Invisible Stone, or any game rule that hides it) */
#define PEQ_HIDE_PRIMARY   0x01   /* signal slot +232 (stats +248 task, item stats +180) */
#define PEQ_HIDE_SECONDARY 0x02   /* signal slot +224 (stats +256 task: shield or 2nd dual blade) */
#define PEQ_HIDE_TERTIARY  0x04   /* signal slot +240 (stats +264 task, item stats +184) */

#pragma pack(push, 1)
typedef struct {
    uint16_t seq;          /* sender's capture counter (+1 per tick), drives interpolation */
    uint16_t map;          /* g_currentRoomId (base room id) */
    uint8_t  flags;        /* PST_* */
    uint8_t  version;      /* PUPPET_STATE_VER */
    int8_t   tile_x;       /* actor +0xCC / +0xD0: whole-unit render offsets (boots set tile_y = -2) */
    int8_t   tile_y;
    int32_t  x, y;         /* actor +0x58 / +0x5C world position, Q12 */
    int32_t  z;            /* actor +0x50 height_off_z, Q12 (negative = up) */
    int32_t  depth;        /* actor +0x60 pos_z, Q12 (draw depth bias) */
    uint16_t facing;       /* actor +0x9C facing_yaw (65536 = 360 deg) */
    uint16_t model_yaw;    /* actor +0xA2 model_yaw_deg (tilt) */
    uint16_t anim;         /* actor +0x1D0 current animation archive id (absolute file index) */
    uint16_t action_state; /* actor +0x1CC */
    float    anim_time;    /* model +392 current clip time (frames) */
    int16_t  anim_rate_q8; /* model +384 playback rate, Q8 (256 = 1.0) */
    uint16_t model_res;    /* actor +0x1D8 attached model file index (gender + outfit + transform resolved) */
    uint16_t model_base;   /* actor +0x220 base model (1217 Lest / 1233 Frey / transform target) */
    uint16_t anim_base;    /* actor +0x222 clip-set base (14497 Lest / 14255 Frey) */
    uint16_t outfit_base;  /* actor +0x22C (= base model + 1) */
    uint16_t outfit;       /* actor +0x1E8 outfit variant */
    uint16_t scale;        /* actor +0x88 scale_x, Q12 (4096 Lest, 3904 Frey) */
    uint16_t carried;      /* v4: item held up = word 0 of the held item's record (actor +0x108 -> +380: id in
                              bits 0..10, quantity in 11..15; 0 = none). Sent only while stats +178 != 0, not
                              riding, and actor +0x108 is an item visual (+0x10 bit 0x10) */
    uint16_t weapon;       /* stats +180 primary held-model item id (weapon / tool; dual blades spawn 2 models) */
    uint16_t shield;       /* stats +182 secondary held-model item id; bit 15 = suppressed by dual blades */
    uint16_t accessory;    /* stats +184 tertiary held-model item id (category 0x23, head-bone model) */
    uint8_t  equip_hide;   /* PEQ_* */
    uint16_t mount_char;   /* v3: char id (actor +0x08) of the ridden monster (actor +0x108) while PST_RIDING, else 0 */
    uint8_t  carrier;      /* v5: player index + 1 of the player whose puppet carries the sender (glove grab: actor
                              +0x110 is that puppet and the tick is Actor_TickWhileCarriedByMount), 0 = none */
    uint16_t lifted;       /* char id (actor +0x08) of a non-item actor the sender carries overhead (a glove-grabbed
                              monster, a battle-seed plant, a companion: stats +178 = 1108, tick
                              Actor_TickHeldItem_FollowOrThrowOrDrop); 0 = none. Was reserved (zero) before 2026-10-21 */
} PuppetState;
#pragma pack(pop)

typedef char puppet_state_size_check[(sizeof(PuppetState) == 64) ? 1 : -1];

int  puppet_install(void);                           /* verify code bytes once; 0 = puppets disabled */
int  puppet_capture(PuppetState *out);               /* local slot 0 -> state; returns the map id (0 if not in a world) */
void puppet_update(int peer, const PuppetState *s);  /* newest received state for peer 1..3 (any order, duplicates ok) */
void puppet_tick(void);                              /* once per game tick, before Task_RunTickChain (mp.c's tick hook) */
void puppet_world_unloading(void);                   /* title / world teardown: forget bodies, touch nothing */
void puppet_forget_peer(int peer);                   /* peer left: despawn its body */
int   puppet_flags(int peer);                       /* peer 1..3 -> PST_* of its newest fresh state, -1 none */
void *puppet_actor(int peer);                        /* peer 1..3 -> its live body (Actor_t*), or NULL */
int  puppet_player_of(void *actor);                  /* Actor_t* -> peer index 1..3 whose body it is, or 0 */

/* Spells and weapon-skill effects (companions.c v5, DESIGN.md section 7 "Spells"). Sender: the seq of the newest
 * PuppetState captured (the state before this tick chain, so a cast made in it belongs to it). Receiver: 1 when
 * peer 1..3 has a body here that is shown (not hidden, not dying), with *body = it and *past = how many sender
 * ticks its playback clock is past the state `seq` (negative = not there yet); 0 otherwise. */
uint16_t puppet_capture_seq(void);
int  puppet_fx_clock(int peer, uint16_t seq, double *past, void **body);

/* Mounts (companions.c owns the mount actor). While the peer's state says PST_RIDING and `mount` is
 * set (and its char id matches mount_char), the body is seated on it the way
 * Player_BeginMountTransitionAndInstallTickAndAnchor seats the player: body +0x10 |= 0x4000, body
 * +0x108 = mount, node +128 = Sprite_RecomputeBillboardBasisFromAnchorMatrix (draws the body at the
 * mount's signal-slot seat transform), node +152 = body. NULL / another actor unseats at once. */
void puppet_set_mount(int peer, void *mount);
/* The mount actor is being destroyed: unseat every body that sits on it (call from its destroy). */
void puppet_mount_gone(void *mount);

/* The local player's carry pose while it holds another player (pvp_grab.inc, DESIGN.md section 11):
 * HOLD_ON lifts and then shows the carry clips over the game's idle / walk / run, HOLD_THROW plays the
 * throw clip once and ends, HOLD_OFF puts the game's clip back. Applied in puppet_capture. */
#define PUPPET_HOLD_OFF   0
#define PUPPET_HOLD_ON    1
#define PUPPET_HOLD_THROW 2
void puppet_set_hold_pose(int mode);

/* Every tick AFTER monsters_tick / companions_tick applied their streams (grounditems_tick calls it first):
 * a monster mirror or companion puppet that another player carries overhead (PuppetState.lifted) is
 * drawn above that player's puppet here, not standing inside it (DESIGN.md section 7, "Lifted actors"). */
void puppet_lift_tick(void);

/* Blob shadows (DESIGN.md section 7, "Shadows"). puppet_sync_node = Actor_SyncSceneNodeTransformAndAnim for
 * an actor we tick ourselves, keeping at most one entry in the game's shadow list (shadow = 1) or none
 * (shadow = 0): while the pool's pause level is >= 3 (quick menu) the list is not emptied each frame and
 * a ticking actor would stack up to 32 blobs. puppet_shadow_forget clears the actor's entries; call it
 * from the destroy of any actor whose post-tick used puppet_sync_node. */
void puppet_sync_node(void *actor, int shadow);
void puppet_shadow_forget(void *actor);

/* Dizzy chicks (stunfx, DESIGN.md section 7 "Dizzy"). puppet_actor_dizzy: the actor's task tick is the game's dizzy
 * tick (+0xA9F60, IDB Actor_TickFallingDeathAnim): what a sender streams. puppet_dizzy_show: every tick for an actor
 * this PC shows from a stream (a player's body, a companion puppet): flag = the sender says dizzy, shown = drawn
 * here; the game's two chicks (action 24) circle it while both hold and fade out after. puppet_dizzy_forget: call
 * from that actor's destroy. */
int  puppet_actor_dizzy(void *actor);
void puppet_dizzy_show(void *actor, int flag, int shown);
void puppet_dizzy_forget(void *actor);

/* mode=local test helper: capture this PC's player, delay it `delay` ticks (0..60) and feed it to
 * peer 1 with x shifted by dx_q12. Call once per tick before puppet_tick(). */
void puppet_local_echo(int delay, int32_t dx_q12);
